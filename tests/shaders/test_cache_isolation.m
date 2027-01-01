// The cache of validation runs is separate from the real one: CACHE_SHADER_VALIDATION, unchanged identity and keys of the real cache,
// MTLShaderValidationEnabled on every kind of descriptor, and refusal of symlinks, FIFOs and '..'. CPU only, with a mock MTLDevice. --neg plants a
// fault.
#import <CommonCrypto/CommonDigest.h>
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>
#include "cache.h"
#import "shader_pack.h"

static int g_checks = 0;

#define FAIL_HARNESS(fmt, ...)                                            \
  do {                                                                    \
    fprintf(stderr, "FAIL %s:%d: " fmt "\n", __FILE__, __LINE__, ##__VA_ARGS__); \
    return 2;                                                             \
  } while (0)

#define CHECK(cond, fmt, ...)                                             \
  do {                                                                    \
    g_checks++;                                                           \
    if (!(cond)) FAIL_HARNESS(fmt, ##__VA_ARGS__);                        \
  } while (0)

// Mock Metal 4 objects; no real device is made

@interface MockArch : NSObject
@property (nonatomic, copy) NSString *name;
@end
@implementation MockArch @end

@interface MockPSO : NSObject
@property (nonatomic, copy) NSString *kind;
@property (nonatomic) BOOL hasOptions;
@property (nonatomic) MTLShaderValidation shaderValidation;
@property (nonatomic) BOOL specialized;
@end
@implementation MockPSO @end

@interface MockLibrary : NSObject
@property (nonatomic, copy) NSArray<NSString *> *functionNames;
@end
@interface MockFunction : NSObject
@property (nonatomic) MTLFunctionType functionType;
@end
@implementation MockFunction @end
@implementation MockLibrary
- (id)newFunctionWithName:(NSString *)name {
  NSNumber *kind = @{@"cs": @(MTLFunctionTypeKernel), @"ps": @(MTLFunctionTypeFragment),
                     @"ms": @(MTLFunctionTypeMesh), @"vs": @(MTLFunctionTypeVertex)}[name];
  if (!kind) return nil;
  MockFunction *fn = [MockFunction new];
  fn.functionType = kind.unsignedIntegerValue;
  return fn;
}
@end

@interface MockSerializer : NSObject
@property (nonatomic, strong) NSMutableArray<NSString *> *records;
@end
@implementation MockSerializer
- (instancetype)init {
  if ((self = [super init])) _records = [NSMutableArray array];
  return self;
}
- (BOOL)serializeAsArchiveAndFlushToURL:(NSURL *)url error:(NSError **)error {
  NSMutableString *s = [NSMutableString stringWithString:@"MOCK_MTL4A_V1\n"];
  @synchronized(self.records) {
    for (NSString *r in self.records) [s appendFormat:@"%@\n", r];
  }
  NSData *d = [s dataUsingEncoding:NSUTF8StringEncoding];
  BOOL ok = [d writeToURL:url atomically:NO];
  if (!ok && error) {
    *error = [NSError errorWithDomain:@"MockCache" code:1 userInfo:@{NSLocalizedDescriptionKey: @"mock write failed"}];
  }
  return ok;
}
@end

@interface MockArchive : NSObject
@property (nonatomic, strong) NSSet<NSString *> *entries;
@property (nonatomic, strong) NSMutableArray<MockPSO *> *lookups;
@end
@implementation MockArchive
- (instancetype)initWithEntries:(NSSet<NSString *> *)entries {
  if ((self = [super init])) {
    _entries = entries;
    _lookups = [NSMutableArray array];
  }
  return self;
}
- (NSString *)tagForDesc:(MTL4PipelineDescriptor *)desc kind:(NSString *)kind {
  MTLShaderValidation sv = desc.options ? desc.options.shaderValidation : MTLShaderValidationDefault;
  return [NSString stringWithFormat:@"%@:opt=%d:sv=%ld", kind, desc.options != nil ? 1 : 0, (long)sv];
}
- (id)lookupDesc:(MTL4PipelineDescriptor *)desc kind:(NSString *)kind error:(NSError **)error {
  NSString *tag = [self tagForDesc:desc kind:kind];
  if (![self.entries containsObject:tag]) {
    if (error) {
      *error = [NSError errorWithDomain:@"MockCache" code:2
                               userInfo:@{NSLocalizedDescriptionKey:
                                          [NSString stringWithFormat:@"archive mismatch: missing %@", tag]}];
    }
    return nil;
  }
  MockPSO *p = [MockPSO new];
  p.kind = kind;
  p.hasOptions = (desc.options != nil);
  p.shaderValidation = desc.options ? desc.options.shaderValidation : MTLShaderValidationDefault;
  @synchronized(self.lookups) { [self.lookups addObject:p]; }
  return p;
}
- (id)newComputePipelineStateWithDescriptor:(MTL4ComputePipelineDescriptor *)desc error:(NSError **)error {
  return [self lookupDesc:desc kind:@"compute" error:error];
}
- (id)newRenderPipelineStateWithDescriptor:(MTL4PipelineDescriptor *)desc error:(NSError **)error {
  NSString *kind = [desc isKindOfClass:MTL4MeshRenderPipelineDescriptor.class] ? @"mesh" : @"render";
  return [self lookupDesc:desc kind:kind error:error];
}
@end

@interface MockDevice : NSObject
@property (nonatomic, copy) NSString *name;
@property (nonatomic, strong) MockArch *architecture;
@property (nonatomic) BOOL shouldMaximizeConcurrentCompilation;
@property (nonatomic, strong) NSMutableArray<MockPSO *> *compiled;
@property (nonatomic, strong) NSMutableArray<MockPSO *> *specialized;
@property (nonatomic, strong) NSMutableArray<MockArchive *> *archives;
@property (nonatomic, strong) dispatch_semaphore_t compileEntered;
@property (nonatomic, strong) dispatch_semaphore_t compileRelease;
@end

@interface MockCompiler : NSObject
@property (nonatomic, weak) MockDevice *dev;
@property (nonatomic, strong) MockSerializer *ser;
@end
@implementation MockCompiler
- (id)recordDesc:(MTL4PipelineDescriptor *)desc kind:(NSString *)kind specialized:(BOOL)spec {
  MockPSO *p = [MockPSO new];
  p.kind = kind;
  p.hasOptions = (desc.options != nil);
  p.shaderValidation = desc.options ? desc.options.shaderValidation : MTLShaderValidationDefault;
  p.specialized = spec;
  MockDevice *dev = self.dev;
  if (dev && dev.compileEntered && dev.compileRelease) {
    dispatch_semaphore_signal(dev.compileEntered);
    dispatch_semaphore_wait(dev.compileRelease, DISPATCH_TIME_FOREVER);
  }
  if (dev) {
    if (spec) {
      @synchronized(dev.specialized) { [dev.specialized addObject:p]; }
    } else {
      @synchronized(dev.compiled) { [dev.compiled addObject:p]; }
    }
  }
  if (self.ser && !spec) {
    NSString *tag = [NSString stringWithFormat:@"%@:opt=%d:sv=%ld", kind, p.hasOptions ? 1 : 0, (long)p.shaderValidation];
    @synchronized(self.ser.records) { [self.ser.records addObject:tag]; }
  }
  return p;
}
- (id)newComputePipelineStateWithDescriptor:(MTL4ComputePipelineDescriptor *)desc
                        compilerTaskOptions:(MTL4CompilerTaskOptions *)opts
                                      error:(NSError **)error {
  (void)opts; (void)error;
  return [self recordDesc:desc kind:@"compute" specialized:NO];
}
- (id)newRenderPipelineStateWithDescriptor:(MTL4PipelineDescriptor *)desc
                       compilerTaskOptions:(MTL4CompilerTaskOptions *)opts
                                     error:(NSError **)error {
  (void)opts; (void)error;
  NSString *kind = [desc isKindOfClass:MTL4MeshRenderPipelineDescriptor.class] ? @"mesh" : @"render";
  return [self recordDesc:desc kind:kind specialized:NO];
}
- (id)newRenderPipelineStateBySpecializationWithDescriptor:(MTL4PipelineDescriptor *)desc
                                                  pipeline:(id)base
                                                     error:(NSError **)error {
  (void)base; (void)error;
  NSString *kind = [desc isKindOfClass:MTL4MeshRenderPipelineDescriptor.class] ? @"mesh" : @"render";
  return [self recordDesc:desc kind:kind specialized:YES];
}
@end

@implementation MockDevice
- (instancetype)init {
  if ((self = [super init])) {
    _name = @"MockGPU";
    _architecture = [MockArch new];
    _architecture.name = @"mock_arch_1";
    _compiled = [NSMutableArray array];
    _specialized = [NSMutableArray array];
    _archives = [NSMutableArray array];
  }
  return self;
}
- (void)resetRecords {
  [self.compiled removeAllObjects];
  [self.specialized removeAllObjects];
  [self.archives removeAllObjects];
}
- (id)newCompilerWithDescriptor:(MTL4CompilerDescriptor *)desc error:(NSError **)error {
  (void)error;
  MockCompiler *c = [MockCompiler new];
  c.dev = self;
  c.ser = (MockSerializer *)desc.pipelineDataSetSerializer;
  return c;
}
- (id)newPipelineDataSetSerializerWithDescriptor:(MTL4PipelineDataSetSerializerDescriptor *)desc {
  (void)desc;
  return [MockSerializer new];
}
- (id)newLibraryWithData:(dispatch_data_t)data error:(NSError **)error {
  (void)data; (void)error;
  MockLibrary *lib = [MockLibrary new];
  lib.functionNames = @[ @"main0" ];
  return lib;
}
- (id)newArchiveWithURL:(NSURL *)url error:(NSError **)error {
  NSString *txt = [NSString stringWithContentsOfURL:url encoding:NSUTF8StringEncoding error:error];
  if (!txt || ![txt hasPrefix:@"MOCK_MTL4A_V1\n"]) return nil;
  NSMutableSet<NSString *> *set = [NSMutableSet set];
  for (NSString *line in [txt componentsSeparatedByString:@"\n"]) {
    if (line.length && ![line isEqualToString:@"MOCK_MTL4A_V1"]) [set addObject:line];
  }
  MockArchive *a = [[MockArchive alloc] initWithEntries:set];
  @synchronized(self.archives) { [self.archives addObject:a]; }
  return a;
}
@end

// Helpers

typedef struct {
  uint32_t magic, version;
  uint8_t identity[32];
  uint32_t shards, entries;
} TestManHead;

static void computeExpectedIdentity(NSString *devName, NSString *archName, BOOL val, uint8_t out[32]) {
  char os[64] = {0};
  size_t len = sizeof os - 1;
  sysctlbyname("kern.osversion", os, &len, NULL, 0);
  NSString *s = val
      ? [NSString stringWithFormat:@"%@|%@|%s|%d|sv=1", devName, archName, os, CACHE_VERSION]
      : [NSString stringWithFormat:@"%@|%@|%s|%d", devName, archName, os, CACHE_VERSION];
  CC_SHA256(s.UTF8String, (CC_LONG)strlen(s.UTF8String), out);
}

static void computeLegacyProdKey(const CacheDesc *in, uint8_t out[32]) {
  // The byte layout of keyOf() without validation, for a CacheDesc already in canonical form.
  CacheDesc d = *in;
  if (d.kind == CACHE_RENDER || d.kind == CACHE_MESH) {
    if (!d.samples) d.samples = 1;
  }
  CC_SHA256_CTX h;
  CC_SHA256_Init(&h);
  uint32_t head[3] = {CACHE_VERSION, 0, d.kind};
  CC_SHA256_Update(&h, head, sizeof head);
  const CacheStage *s[5] = {&d.compute, &d.vertex, &d.fragment, &d.object, &d.mesh};
  for (int i = 0; i < 5; i++) {
    uint8_t sha[32] = {0};
    uint32_t n = 0;
    if (s[i]->lib && s[i]->bytes) {
      CC_SHA256(s[i]->lib, (CC_LONG)s[i]->bytes, sha);
      n = s[i]->name ? (uint32_t)strlen(s[i]->name) + 1 : 0;
    }
    CC_SHA256_Update(&h, sha, 32);
    CC_SHA256_Update(&h, &n, 4);
    if (n) CC_SHA256_Update(&h, s[i]->name, n);
  }
  CC_SHA256_Update(&h, d.group, sizeof d.group);
  CC_SHA256_Update(&h, d.format, sizeof d.format);
  CC_SHA256_Update(&h, d.blend, sizeof d.blend);
  uint32_t t[7] = {d.targets, d.samples, d.topology, d.mapping, d.alpha_to_coverage, d.alpha_to_one, d.indirect};
  CC_SHA256_Update(&h, t, sizeof t);
  CC_SHA256_Final(out, &h);
}

@interface FileSnap : NSObject
@property (nonatomic, copy) NSString *name;
@property (nonatomic) off_t size;
@property (nonatomic) time_t mtimeSec;
@property (nonatomic) long mtimeNsec;
@property (nonatomic, strong) NSData *sha256;
@end
@implementation FileSnap @end

static NSDictionary<NSString *, FileSnap *> *snapshotDirFiles(NSString *dir, BOOL ignoreValidateDir, struct timespec *dirMtimeOut) {
  struct stat dsb;
  if (dirMtimeOut && lstat(dir.fileSystemRepresentation, &dsb) == 0) *dirMtimeOut = dsb.st_mtimespec;
  NSArray<NSString *> *names = [NSFileManager.defaultManager contentsOfDirectoryAtPath:dir error:nil];
  NSMutableDictionary<NSString *, FileSnap *> *map = [NSMutableDictionary dictionary];
  for (NSString *n in names) {
    if (ignoreValidateDir && [n isEqualToString:@"validate"]) continue;
    NSString *full = [dir stringByAppendingPathComponent:n];
    struct stat sb;
    if (lstat(full.fileSystemRepresentation, &sb) != 0) continue;
    FileSnap *fs = [FileSnap new];
    fs.name = n;
    fs.size = sb.st_size;
    fs.mtimeSec = sb.st_mtimespec.tv_sec;
    fs.mtimeNsec = sb.st_mtimespec.tv_nsec;
    if (S_ISREG(sb.st_mode)) {
      NSData *d = [NSData dataWithContentsOfFile:full];
      uint8_t dig[32] = {0};
      if (d) CC_SHA256(d.bytes, (CC_LONG)d.length, dig);
      fs.sha256 = [NSData dataWithBytes:dig length:32];
    }
    map[n] = fs;
  }
  return map;
}

static BOOL snapshotsEqual(NSDictionary<NSString *, FileSnap *> *a, NSDictionary<NSString *, FileSnap *> *b) {
  if (a.count != b.count) return NO;
  for (NSString *k in a) {
    FileSnap *fa = a[k], *fb = b[k];
    if (!fb) return NO;
    if (fa.size != fb.size || fa.mtimeSec != fb.mtimeSec || fa.mtimeNsec != fb.mtimeNsec) return NO;
    if ((fa.sha256 == nil) != (fb.sha256 == nil)) return NO;
    if (fa.sha256 && ![fa.sha256 isEqualToData:fb.sha256]) return NO;
  }
  return YES;
}

static BOOL writeSignedManifest(NSString *path, uint32_t magic, const uint8_t identity[32]) {
  TestManHead h = {magic, CACHE_VERSION, {0}, 0, 0};
  memcpy(h.identity, identity, 32);
  NSMutableData *d = [NSMutableData dataWithBytes:&h length:sizeof h];
  uint8_t sha[32];
  CC_SHA256(d.bytes, (CC_LONG)d.length, sha);
  [d appendBytes:sha length:32];
  return [d writeToFile:path atomically:YES];
}

static NSString *shaHex(const void *bytes, size_t len) {
  uint8_t sha[32]; char text[65];
  CC_SHA256(bytes, (CC_LONG)len, sha);
  for (unsigned i = 0; i < 32; i++) snprintf(text + 2*i, 3, "%02x", sha[i]);
  return @(text);
}

static int testShaderPack(NSString *root, MockDevice *dev, CacheDesc compute, CacheDesc render, CacheDesc mesh) {
  NSString *manifest = [root stringByAppendingPathComponent:@"pack.json"];
  NSString *path = [root stringByAppendingPathComponent:@"1122334455667788.metallib"];
  uint64_t hash = 0x1122334455667788ull;
  static const DxilAbi abi = {.n_res_heap = 1, .gx = 64, .gy = 1, .gz = 1};
  NSArray<NSString *> *stages = @[@"cs", @"ps", @"ms", @"vs"];
  CacheDesc descs[] = {compute, render, mesh, render};
  for (int route = 0; route < 2; ++route) for (int i = 0; i < 4; ++i) {
    BOOL msl = route == 1;
    const DxilAbi *layout = msl ? NULL : &abi;
    size_t bytes = msl ? 0 : sizeof abi;
    CacheDesc d = descs[i];
    CacheStage *stage = i == 0 ? &d.compute : i == 1 ? &d.fragment : i == 2 ? &d.mesh : &d.vertex;
    CacheStage stock = *stage;
    CacheKey original, first, second;
    CHECK(cacheKeyOf(0, &d, &original), "stock key");
    NSMutableDictionary *row = [@{@"guest_hash": @"1122334455667788", @"stage": stages[i],
                                  @"entry": stages[i], @"stock_sha256": shaHex(stock.lib, stock.bytes)} mutableCopy];
    if (msl) row[@"route"] = @"msl";
    else row[@"abi_sha256"] = shaHex(&abi, sizeof abi);
    if (i == 0 || i == 2) row[@"group"] = @[@(d.group[0]), @1, @1];
    for (int variant = 0; variant < 2; variant++) {
      if (msl && variant) row[@"abi_sha256"] = NSNull.null;
      if (!msl && variant) row[@"route"] = @"msc";
      if (i == 0) {
        if (variant || msl) row[@"indirect"] = variant ? @YES : @NO;
        row[@"grid"] = variant ? nil : @[@60, @68, @1];
        if (variant && !msl) row[@"resources"] = @[@4096];
      }
      NSData *lib = [(variant ? @"MTLBsecond" : @"MTLBfirst") dataUsingEncoding:NSUTF8StringEncoding];
      row[@"sha256"] = shaHex(lib.bytes, lib.length);
      CHECK([lib writeToFile:path atomically:YES], "pack lib");
      CHECK([[NSJSONSerialization dataWithJSONObject:@[row] options:0 error:NULL] writeToFile:manifest atomically:YES], "manifest");
      XNShaderPack *pack = [XNShaderPack load:root.UTF8String device:(id)dev];
      CHECK([pack containsGuest:hash] && ![pack containsGuest:hash + 1], "guest lookup");
      CacheStage other = stock;
      other.bytes--;
      CHECK(![pack apply:&other guest:hash stage:stages[i] abi:layout bytes:bytes group:d.group], "wrong stock variant");
      DxilAbi bad = abi; bad.flags = 1;
      CHECK(![pack apply:stage guest:hash stage:stages[i] abi:&bad bytes:sizeof bad group:d.group], "ABI mismatch");
      CHECK(![pack apply:stage guest:hash stage:stages[i] abi:msl ? &abi : NULL
                   bytes:msl ? sizeof abi : 0 group:d.group], "wrong route");
      CHECK(![pack apply:stage guest:hash stage:stages[i] abi:NULL bytes:sizeof abi group:d.group], "missing ABI data");
      CHECK(![pack apply:stage guest:hash stage:@"wrong" abi:layout bytes:bytes group:d.group], "wrong stage");
      CHECK(![pack apply:stage guest:hash+1 stage:stages[i] abi:layout bytes:bytes group:d.group], "wrong guest");
      if (i == 0 || i == 2) {
        uint32_t wrong[3] = {128, 1, 1};
        CHECK(![pack apply:stage guest:hash stage:stages[i] abi:layout bytes:bytes group:wrong], "threadgroup mismatch");
      }
      CacheKey k;
      CHECK(cacheKeyOf(0, &d, &k) && !memcmp(&original, &k, sizeof k), "miss preserves stock key");
      XNPackedStage *selected = [pack apply:stage guest:hash stage:stages[i] abi:layout bytes:bytes group:d.group];
      CHECK(selected && !strcmp(stage->name, stages[i].UTF8String), "entry selected");
      if (i == 0) {
        MTLSize g = MTLSizeMake(64, 1, 1), grid = MTLSizeMake(60, 68, 1), zero = MTLSizeMake(0, 0, 0);
        BOOL ind = variant != 0;
        CHECK([selected matchesDispatch:ind group:g grid:ind ? zero : grid waveSplit:1 resourcesMatch:YES], "matching dispatch");
        CHECK(![selected matchesDispatch:!ind group:g grid:grid waveSplit:1 resourcesMatch:YES], "wrong dispatch mode");
        CHECK(![selected matchesDispatch:ind group:grid grid:grid waveSplit:1 resourcesMatch:YES], "wrong physical group");
        CHECK([selected matchesDispatch:ind group:g grid:grid waveSplit:4 resourcesMatch:YES] == msl, "split-grid contract");
        if (!ind) CHECK(![selected matchesDispatch:NO group:g grid:zero waveSplit:1 resourcesMatch:YES], "wrong direct grid");
        if (ind && !msl) CHECK(![selected matchesDispatch:YES group:g grid:zero waveSplit:1 resourcesMatch:NO], "resource mismatch");
      }
      CHECK(cacheKeyOf(0, &d, &k) && memcmp(&original, &k, sizeof k), "replacement isolated from stock");
      stage->name = stock.name;
      CacheKey *content = variant ? &second : &first;
      CHECK(cacheKeyOf(0, &d, content) && memcmp(content, &k, sizeof k), "same library, different entry");
      *stage = stock;
    }
    CHECK(memcmp(&first, &second, sizeof first), "same entry, different bytes must isolate cache");
    NSMutableArray *invalid = [@[@{@"route": @"other"}, @{@"route": NSNull.null},
                                 @{@"abi_sha256": msl ? shaHex(&abi, sizeof abi) : NSNull.null},
                                 @{@"entry": i == 0 ? @"ps" : @"cs"}, @{@"indirect": @1}] mutableCopy];
    if (i == 0) {
      [invalid addObject:@{@"grid": @[@1, @1, @1]}];
      if (msl) [invalid addObject:@{@"resources": @[@4096]}];
    } else [invalid addObject:@{@"indirect": @YES}];
    for (NSDictionary *fields in invalid) {
      NSMutableDictionary *wrong = [row mutableCopy];
      [wrong addEntriesFromDictionary:fields];
      CHECK([[NSJSONSerialization dataWithJSONObject:@[wrong] options:0 error:NULL] writeToFile:manifest atomically:YES], "invalid row");
      XNShaderPack *rejected = [XNShaderPack load:root.UTF8String device:(id)dev];
      CHECK(![rejected containsGuest:hash] && atomic_load(&rejected->fallbacks) == 1, "invalid row rejected");
    }
    CHECK([[NSJSONSerialization dataWithJSONObject:(@[row, row]) options:0 error:NULL] writeToFile:manifest atomically:YES], "duplicate manifest");
    XNShaderPack *dupe = [XNShaderPack load:root.UTF8String device:(id)dev];
    CHECK(![dupe containsGuest:hash], "ambiguous guest rejected");
    CHECK([[NSJSONSerialization dataWithJSONObject:@[row] options:0 error:NULL] writeToFile:manifest atomically:YES], "restore manifest");
    CHECK([@"MTLBcorrupt" writeToFile:path atomically:YES encoding:NSUTF8StringEncoding error:NULL], "damage library");
    XNShaderPack *damaged = [XNShaderPack load:root.UTF8String device:(id)dev];
    CHECK(![damaged containsGuest:hash], "damaged library rejected");
    CHECK([@"[{},null]" writeToFile:manifest atomically:YES encoding:NSUTF8StringEncoding error:NULL], "malformed manifest");
    XNShaderPack *badPack = [XNShaderPack load:root.UTF8String device:(id)dev];
    CHECK(atomic_load(&badPack->fallbacks) == 2 && ![badPack apply:stage guest:hash stage:stages[i]
          abi:&abi bytes:sizeof abi group:d.group] && stage->lib == stock.lib, "malformed entries leave stock intact");
  }
  return 0;
}

// Main Test Suite

static int runTests(int negMode) {
  @autoreleasepool {
    char tmpl[] = XN_TEST_TMP "/xn_t4_1_cache_XXXXXX";
    if (!mkdtemp(tmpl)) FAIL_HARNESS("mkdtemp failed: %s", strerror(errno));
    NSString *root = @(tmpl);
    NSString *prodDir = [root stringByAppendingPathComponent:@"prod"];
    NSString *valDir = [prodDir stringByAppendingPathComponent:@"validate"];

    static const uint8_t csBytes[] = "FAKE_METALLIB_COMPUTE_01";
    static const uint8_t vsBytes[] = "FAKE_METALLIB_VERTEX_02";
    static const uint8_t fsBytes[] = "FAKE_METALLIB_FRAGMENT_03";
    static const uint8_t msBytes[] = "FAKE_METALLIB_MESH_04";

    CacheDesc dCompute = {
      .kind = CACHE_COMPUTE,
      .compute = {.lib = csBytes, .bytes = sizeof csBytes, .name = "main0"},
      .group = {64, 1, 1}
    };
    CacheDesc dRender = {
      .kind = CACHE_RENDER,
      .vertex = {.lib = vsBytes, .bytes = sizeof vsBytes, .name = "main0"},
      .fragment = {.lib = fsBytes, .bytes = sizeof fsBytes, .name = "main0"},
      .targets = 1,
      .format = {(uint32_t)MTLPixelFormatBGRA8Unorm},
      .samples = 1,
      .topology = (uint32_t)MTLPrimitiveTopologyClassTriangle
    };
    CacheDesc dMesh = {
      .kind = CACHE_MESH,
      .mesh = {.lib = msBytes, .bytes = sizeof msBytes, .name = "main0"},
      .fragment = {.lib = fsBytes, .bytes = sizeof fsBytes, .name = "main0"},
      .group = {32, 1, 1},
      .targets = 1,
      .format = {(uint32_t)MTLPixelFormatRGBA16Float},
      .samples = 1
    };

    MockDevice *dev = [MockDevice new];
    char why[160] = {0};

    CHECK(!testShaderPack(root, dev, dCompute, dRender, dMesh), "pack isolation and fallback");

    // Test 1: without validation, identity and keys have not changed
    CacheConfig prodCfg = {.version = CACHE_VERSION, .flags = 0, .dir = prodDir.UTF8String, .seal_entries = 16};
    Cache *prod = cacheOpen((__bridge void *)dev, &prodCfg, why);
    CHECK(prod != NULL, "prod cacheOpen failed: %s", why);

    CacheKey prodKeyC = {0}, prodKeyR = {0}, prodKeyM = {0};
    CHECK(cacheKeyOf(prodCfg.flags, &dCompute, &prodKeyC) == 1, "prod cacheKeyOf compute failed");
    CHECK(cacheKeyOf(prodCfg.flags, &dRender, &prodKeyR) == 1, "prod cacheKeyOf render failed");
    CHECK(cacheKeyOf(prodCfg.flags, &dMesh, &prodKeyM) == 1, "prod cacheKeyOf mesh failed");

    uint8_t expLegacyC[32], expLegacyR[32], expLegacyM[32];
    computeLegacyProdKey(&dCompute, expLegacyC);
    computeLegacyProdKey(&dRender, expLegacyR);
    computeLegacyProdKey(&dMesh, expLegacyM);
    CHECK(memcmp(prodKeyC.b, expLegacyC, 32) == 0, "prod compute key drifted from legacy keyOf");
    CHECK(memcmp(prodKeyR.b, expLegacyR, 32) == 0, "prod render key drifted from legacy keyOf");
    CHECK(memcmp(prodKeyM.b, expLegacyM, 32) == 0, "prod mesh key drifted from legacy keyOf");

    CHECK(cachePipelineEx(prod, &dCompute, NULL, why) != NULL, "prod compute pipeline failed: %s", why);
    CHECK(cachePipelineEx(prod, &dRender, NULL, why) != NULL, "prod render pipeline failed: %s", why);
    CHECK(cachePipelineEx(prod, &dMesh, NULL, why) != NULL, "prod mesh pipeline failed: %s", why);
    CHECK(cacheFlush(prod) == 1, "prod cacheFlush failed");
    CHECK(dev.compiled.count == 3, "expected 3 prod compiles, got %lu", (unsigned long)dev.compiled.count);
    for (MockPSO *p in dev.compiled) {
      CHECK(!p.hasOptions && p.shaderValidation == MTLShaderValidationDefault,
            "prod compile unexpectedly set pipeline options/shaderValidation");
    }
    cacheClose(prod);

    // Inspect production manifest header byte-for-byte
    NSData *prodMan = [NSData dataWithContentsOfFile:[prodDir stringByAppendingPathComponent:@"manifest"]];
    CHECK(prodMan != nil && prodMan.length >= sizeof(TestManHead) + 32, "prod manifest missing");
    TestManHead pmh;
    memcpy(&pmh, prodMan.bytes, sizeof pmh);
    uint8_t expProdId[32], expValId[32];
    computeExpectedIdentity(dev.name, dev.architecture.name, NO, expProdId);
    computeExpectedIdentity(dev.name, dev.architecture.name, YES, expValId);
    CHECK(pmh.magic == 0x434e5831u, "prod manifest magic changed: 0x%x", pmh.magic);
    CHECK(pmh.version == CACHE_VERSION, "prod manifest version mismatch");
    CHECK(memcmp(pmh.identity, expProdId, 32) == 0, "prod manifest identity drifted from legacy formula");
    CHECK(memcmp(expProdId, expValId, 32) != 0, "prod and val identities must differ");

    // Snapshot every prod file (names, sizes, SHA-256, nanosecond mtimes) + dir mtime
    struct timespec prodDirMtimeBefore = {0};
    NSDictionary<NSString *, FileSnap *> *prodSnapBefore = snapshotDirFiles(prodDir, NO, &prodDirMtimeBefore);
    CHECK(prodSnapBefore.count >= 2, "expected manifest + shard in prod dir");
    usleep(15000); // Ensure any accidental write/touch visibly changes mtime

    // Test 2: Refuse CACHE_SHADER_VALIDATION on prod, traversals, symlinks, intermediate symlinks, APFS case
    CacheConfig badValProd = {.version = CACHE_VERSION, .flags = CACHE_SHADER_VALIDATION, .dir = prodDir.UTF8String};
    memset(why, 0, sizeof why);
    CHECK(cacheOpen((__bridge void *)dev, &badValProd, why) == NULL, "val open on prod dir must fail closed");

    CacheConfig badValProdRo = {.version = CACHE_VERSION, .flags = CACHE_SHADER_VALIDATION | CACHE_READ_ONLY, .dir = prodDir.UTF8String};
    CHECK(cacheOpen((__bridge void *)dev, &badValProdRo, why) == NULL, "RO val open on prod dir must fail closed");

    NSString *dotdotProd = [prodDir stringByAppendingString:@"/validate/.."];
    CacheConfig badDotDot = {.version = CACHE_VERSION, .flags = CACHE_SHADER_VALIDATION, .dir = dotdotProd.UTF8String};
    CHECK(cacheOpen((__bridge void *)dev, &badDotDot, why) == NULL, "abs validate/.. traversal must fail closed");

    // Relative paths with '..' and '.' before normalization (while prod/validate does not exist yet)
    char savedCwd[PATH_MAX] = {0};
    CHECK(getcwd(savedCwd, sizeof savedCwd) != NULL, "getcwd failed");
    CHECK(chdir(root.UTF8String) == 0, "chdir(root) failed");
    {
      CacheConfig badRelDotDot = {.version = CACHE_VERSION, .flags = CACHE_SHADER_VALIDATION, .dir = "prod/validate/.."};
      CHECK(cacheOpen((__bridge void *)dev, &badRelDotDot, why) == NULL, "relative prod/validate/.. must fail closed");

      CacheConfig badSubDotDot = {.version = CACHE_VERSION, .flags = CACHE_SHADER_VALIDATION, .dir = "sub/../validate"};
      CHECK(cacheOpen((__bridge void *)dev, &badSubDotDot, why) == NULL, "relative sub/../validate must fail closed");

      CacheConfig badRelDot = {.version = CACHE_VERSION, .flags = CACHE_SHADER_VALIDATION, .dir = "./validate"};
      CHECK(cacheOpen((__bridge void *)dev, &badRelDot, why) == NULL, "relative ./validate must fail closed");

      struct stat tmpSb;
      CHECK(lstat("validate", &tmpSb) != 0 && errno == ENOENT, "refused sub/../validate unexpectedly created validate/");

      // Intermediate symlink alias -> prod (both relative alias/validate and absolute <root>/alias/validate)
      CHECK(symlink(prodDir.UTF8String, "alias") == 0, "symlink alias->prod failed");
      CacheConfig badRelAlias = {.version = CACHE_VERSION, .flags = CACHE_SHADER_VALIDATION, .dir = "alias/validate"};
      CHECK(cacheOpen((__bridge void *)dev, &badRelAlias, why) == NULL, "relative alias/validate symlink must fail closed");

      NSString *absAliasVal = [[root stringByAppendingPathComponent:@"alias"] stringByAppendingPathComponent:@"validate"];
      CacheConfig badAbsAlias = {.version = CACHE_VERSION, .flags = CACHE_SHADER_VALIDATION, .dir = absAliasVal.UTF8String};
      CHECK(cacheOpen((__bridge void *)dev, &badAbsAlias, why) == NULL, "abs alias/validate symlink must fail closed");
    }
    CHECK(chdir(savedCwd) == 0, "restore chdir failed");

    // Standalone empty APFS case-mismatch: <root>/apfs_empty/Validate (no prod magic, empty)
    NSString *apfsEmptyCap = [root stringByAppendingPathComponent:@"apfs_empty/Validate"];
    NSString *apfsEmptyLow = [root stringByAppendingPathComponent:@"apfs_empty/validate"];
    CHECK([NSFileManager.defaultManager createDirectoryAtPath:apfsEmptyCap withIntermediateDirectories:YES attributes:nil error:nil],
          "mkdir apfs_empty/Validate");
    CacheConfig badEmptyCap = {.version = CACHE_VERSION, .flags = CACHE_SHADER_VALIDATION, .dir = apfsEmptyCap.UTF8String};
    CHECK(cacheOpen((__bridge void *)dev, &badEmptyCap, why) == NULL, "standalone Validate (capital V) must fail closed");
    // Only assert lowercase aliasing refusal on case-insensitive filesystems (where lowercase "validate" resolves to "Validate").
    struct stat ciSb;
    if (lstat(apfsEmptyLow.UTF8String, &ciSb) == 0) {
      CacheConfig badEmptyLow = {.version = CACHE_VERSION, .flags = CACHE_SHADER_VALIDATION, .dir = apfsEmptyLow.UTF8String};
      CHECK(cacheOpen((__bridge void *)dev, &badEmptyLow, why) == NULL, "lowercase validate resolving to APFS Validate must fail closed");
    }

    // Symlink <root>/validate -> <root>/prod (and <root>/validate/sub)
    NSString *symVal = [root stringByAppendingPathComponent:@"validate"];
    CHECK(symlink(prodDir.UTF8String, symVal.UTF8String) == 0, "symlink creation failed");
    CacheConfig badSym = {.version = CACHE_VERSION, .flags = CACHE_SHADER_VALIDATION, .dir = symVal.UTF8String};
    CHECK(cacheOpen((__bridge void *)dev, &badSym, why) == NULL, "symlink validate dir must fail closed");
    NSString *symSub = [symVal stringByAppendingPathComponent:@"sub"];
    CacheConfig badSymSub = {.version = CACHE_VERSION, .flags = CACHE_SHADER_VALIDATION, .dir = symSub.UTF8String};
    CHECK(cacheOpen((__bridge void *)dev, &badSymSub, why) == NULL, "path traversing validate symlink must fail closed");

    // Ancestor named "validate" (not leaf or parent) must be rejected
    NSString *deepNonVal = [root stringByAppendingPathComponent:@"home/validate/a/b/pipelines"];
    CacheConfig badDeep = {.version = CACHE_VERSION, .flags = CACHE_SHADER_VALIDATION, .dir = deepNonVal.UTF8String};
    CHECK(cacheOpen((__bridge void *)dev, &badDeep, why) == NULL, "deep non-validate dir under ancestor validate must fail");

    // Fresh non-validate dir must fail closed AND not be created
    NSString *freshNonVal = [root stringByAppendingPathComponent:@"not_validate_fresh"];
    CacheConfig badFresh = {.version = CACHE_VERSION, .flags = CACHE_SHADER_VALIDATION, .dir = freshNonVal.UTF8String};
    CHECK(cacheOpen((__bridge void *)dev, &badFresh, why) == NULL, "fresh non-validate dir must fail");
    struct stat sb;
    CHECK(lstat(freshNonVal.UTF8String, &sb) != 0 && errno == ENOENT, "refused non-validate dir was unexpectedly created");

    // Verify prod dir is 100% untouched (files, hashes, file mtimes, AND directory mtime)
    struct timespec prodDirMtimeAfter = {0};
    NSDictionary<NSString *, FileSnap *> *prodSnapAfter = snapshotDirFiles(prodDir, NO, &prodDirMtimeAfter);
    CHECK(snapshotsEqual(prodSnapBefore, prodSnapAfter), "prod cache files mutated after refused validation opens");
    CHECK(prodDirMtimeBefore.tv_sec == prodDirMtimeAfter.tv_sec && prodDirMtimeBefore.tv_nsec == prodDirMtimeAfter.tv_nsec,
          "prod directory mtime changed after refused validation opens");

    // A directory named "validate" that holds a production manifest must be refused, whatever OS version wrote it
    NSString *fakeParent = [root stringByAppendingPathComponent:@"fake_prod"];
    NSString *fakeValDir = [fakeParent stringByAppendingPathComponent:@"validate"];
    CHECK([NSFileManager.defaultManager createDirectoryAtPath:fakeParent withIntermediateDirectories:YES attributes:nil error:nil],
          "mkdir fake_prod");
    CHECK([NSFileManager.defaultManager copyItemAtPath:prodDir toPath:fakeValDir error:nil], "copy prod->fake_prod/validate");
    NSDictionary<NSString *, FileSnap *> *fakeSnapBefore = snapshotDirFiles(fakeValDir, NO, NULL);
    usleep(15000);
    CacheConfig badFakeVal = {.version = CACHE_VERSION, .flags = CACHE_SHADER_VALIDATION, .dir = fakeValDir.UTF8String};
    CHECK(cacheOpen((__bridge void *)dev, &badFakeVal, why) == NULL, "prod manifest inside validate/ dir must fail closed");
    CHECK(snapshotsEqual(fakeSnapBefore, snapshotDirFiles(fakeValDir, NO, NULL)), "fake_prod/validate mutated on refusal");

    // Populated validate/ dirs with missing manifest, truncated magic, or unrecognized magic must all fail closed
    NSString *popNoMan = [root stringByAppendingPathComponent:@"pop_noman/validate"];
    CHECK([NSFileManager.defaultManager createDirectoryAtPath:popNoMan withIntermediateDirectories:YES attributes:nil error:nil], "mkdir pop_noman");
    CHECK([@"SHARD" writeToFile:[popNoMan stringByAppendingPathComponent:@"aa.mtl4a"] atomically:YES encoding:NSUTF8StringEncoding error:nil], "write aa.mtl4a");
    NSDictionary<NSString *, FileSnap *> *popNoManSnap = snapshotDirFiles(popNoMan, NO, NULL);
    usleep(15000);
    CacheConfig badPopNoMan = {.version = CACHE_VERSION, .flags = CACHE_SHADER_VALIDATION, .dir = popNoMan.UTF8String};
    CHECK(cacheOpen((__bridge void *)dev, &badPopNoMan, why) == NULL, "populated validate/ without manifest must fail closed");
    CHECK(snapshotsEqual(popNoManSnap, snapshotDirFiles(popNoMan, NO, NULL)), "pop_noman mutated on refusal");

    NSString *popTrunc = [root stringByAppendingPathComponent:@"pop_trunc/validate"];
    CHECK([NSFileManager.defaultManager createDirectoryAtPath:popTrunc withIntermediateDirectories:YES attributes:nil error:nil], "mkdir pop_trunc");
    CHECK([@"SHARD" writeToFile:[popTrunc stringByAppendingPathComponent:@"bb.mtl4a"] atomically:YES encoding:NSUTF8StringEncoding error:nil], "write bb.mtl4a");
    CHECK([@"1X" writeToFile:[popTrunc stringByAppendingPathComponent:@"manifest"] atomically:YES encoding:NSUTF8StringEncoding error:nil], "write truncated manifest");
    NSDictionary<NSString *, FileSnap *> *popTruncSnap = snapshotDirFiles(popTrunc, NO, NULL);
    usleep(15000);
    CacheConfig badPopTrunc = {.version = CACHE_VERSION, .flags = CACHE_SHADER_VALIDATION, .dir = popTrunc.UTF8String};
    CHECK(cacheOpen((__bridge void *)dev, &badPopTrunc, why) == NULL, "populated validate/ with truncated manifest must fail closed");
    CHECK(snapshotsEqual(popTruncSnap, snapshotDirFiles(popTrunc, NO, NULL)), "pop_trunc mutated on refusal");

    NSString *popBadMagic = [root stringByAppendingPathComponent:@"pop_badmagic/validate"];
    CHECK([NSFileManager.defaultManager createDirectoryAtPath:popBadMagic withIntermediateDirectories:YES attributes:nil error:nil], "mkdir pop_badmagic");
    CHECK([@"SHARD" writeToFile:[popBadMagic stringByAppendingPathComponent:@"cc.metallib"] atomically:YES encoding:NSUTF8StringEncoding error:nil], "write cc.metallib");
    CHECK([@"BADMAGIC_DATA_1234567890" writeToFile:[popBadMagic stringByAppendingPathComponent:@"manifest"] atomically:YES encoding:NSUTF8StringEncoding error:nil], "write bad-magic manifest");
    NSDictionary<NSString *, FileSnap *> *popBadSnap = snapshotDirFiles(popBadMagic, NO, NULL);
    usleep(15000);
    CacheConfig badPopMagic = {.version = CACHE_VERSION, .flags = CACHE_SHADER_VALIDATION, .dir = popBadMagic.UTF8String};
    CHECK(cacheOpen((__bridge void *)dev, &badPopMagic, why) == NULL, "populated validate/ with unrecognized magic must fail closed");
    CHECK(snapshotsEqual(popBadSnap, snapshotDirFiles(popBadMagic, NO, NULL)), "pop_badmagic mutated on refusal");

    // Uninitialized validate/ containing pre-planted manifest.tmp -> ../manifest must refuse and not touch ../manifest
    NSString *preTmpDir = [prodDir stringByAppendingPathComponent:@"pretmp/validate"];
    CHECK([NSFileManager.defaultManager createDirectoryAtPath:preTmpDir withIntermediateDirectories:YES attributes:nil error:nil], "mkdir pretmp/validate");
    CHECK(symlink([prodDir stringByAppendingPathComponent:@"manifest"].UTF8String,
                  [preTmpDir stringByAppendingPathComponent:@"manifest.tmp"].UTF8String) == 0, "symlink pretmp manifest.tmp");
    CacheConfig badPreTmp = {.version = CACHE_VERSION, .flags = CACHE_SHADER_VALIDATION, .dir = preTmpDir.UTF8String};
    CHECK(cacheOpen((__bridge void *)dev, &badPreTmp, why) == NULL, "uninitialized validate/ with manifest.tmp must fail closed");
    [NSFileManager.defaultManager removeItemAtPath:[prodDir stringByAppendingPathComponent:@"pretmp"] error:nil];

    // A production manifest of an older OS (another identity, still MANIFEST_MAGIC) inside validate/
    uint8_t oldOsId[32];
    memset(oldOsId, 0xA5, sizeof oldOsId);
    NSString *oldProdValDir = [root stringByAppendingPathComponent:@"old_prod/validate"];
    CHECK([NSFileManager.defaultManager createDirectoryAtPath:oldProdValDir withIntermediateDirectories:YES attributes:nil error:nil],
          "mkdir old_prod/validate");
    CHECK(writeSignedManifest([oldProdValDir stringByAppendingPathComponent:@"manifest"], 0x434e5831u, oldOsId),
          "write old-OS prod manifest");
    CHECK([@"DUMMY_SHARD" writeToFile:[oldProdValDir stringByAppendingPathComponent:@"deadbeef.mtl4a"]
                           atomically:YES encoding:NSUTF8StringEncoding error:nil], "write dummy shard");
    NSDictionary<NSString *, FileSnap *> *oldProdSnap = snapshotDirFiles(oldProdValDir, NO, NULL);
    usleep(15000);
    CacheConfig badOldProd = {.version = CACHE_VERSION, .flags = CACHE_SHADER_VALIDATION, .dir = oldProdValDir.UTF8String};
    CHECK(cacheOpen((__bridge void *)dev, &badOldProd, why) == NULL, "old-OS prod manifest in validate/ must fail closed");
    CHECK(snapshotsEqual(oldProdSnap, snapshotDirFiles(oldProdValDir, NO, NULL)), "old-OS prod shards were touched/unlinked");

    // Test 3: Isolated <prod>/validate/ compiles with MTLShaderValidationEnabled, persists, hits, distinct keys
    [dev resetRecords];
    CacheConfig valCfg = {.version = CACHE_VERSION, .flags = CACHE_SHADER_VALIDATION, .dir = valDir.UTF8String, .seal_entries = 16};
    Cache *val = cacheOpen((__bridge void *)dev, &valCfg, why);
    CHECK(val != NULL, "isolated validate cacheOpen failed: %s", why);

    CacheKey valKeyC = {0}, valKeyR = {0}, valKeyM = {0};
    CHECK(cacheKeyOf(valCfg.flags, &dCompute, &valKeyC) == 1, "val cacheKeyOf compute failed");
    CHECK(cacheKeyOf(valCfg.flags, &dRender, &valKeyR) == 1, "val cacheKeyOf render failed");
    CHECK(cacheKeyOf(valCfg.flags, &dMesh, &valKeyM) == 1, "val cacheKeyOf mesh failed");
    CHECK(memcmp(prodKeyC.b, valKeyC.b, 32) != 0, "compute prod and val keys must differ");
    CHECK(memcmp(prodKeyR.b, valKeyR.b, 32) != 0, "render prod and val keys must differ");
    CHECK(memcmp(prodKeyM.b, valKeyM.b, 32) != 0, "mesh prod and val keys must differ");

    CHECK(cachePipelineEx(val, &dCompute, NULL, why) != NULL, "val compute pipeline failed: %s", why);
    CHECK(cachePipelineEx(val, &dRender, NULL, why) != NULL, "val render pipeline failed: %s", why);
    CHECK(cachePipelineEx(val, &dMesh, NULL, why) != NULL, "val mesh pipeline failed: %s", why);
    // manifest.tmp -> ../manifest is planted before cacheFlush(): writeAtomic must use its own O_EXCL|O_NOFOLLOW temporary files
    NSString *hostileTmp = [valDir stringByAppendingPathComponent:@"manifest.tmp"];
    CHECK(symlink("../manifest", hostileTmp.UTF8String) == 0, "plant manifest.tmp -> ../manifest");
    CHECK(cacheFlush(val) == 1, "val cacheFlush failed");
    CHECK(dev.compiled.count == 3, "expected 3 val compiles, got %lu", (unsigned long)dev.compiled.count);
    for (MockPSO *p in dev.compiled) {
      CHECK(p.hasOptions && p.shaderValidation == MTLShaderValidationEnabled,
            "val %s compile missing explicit MTLShaderValidationEnabled", p.kind.UTF8String);
    }
    cacheClose(val);

    // The production manifest must be untouched after cacheFlush() with that link in place.
    CHECK(snapshotsEqual(prodSnapBefore, snapshotDirFiles(prodDir, YES, NULL)),
          "writeAtomic followed manifest.tmp -> ../manifest symlink into prod cache");
    // Re-opening valDir sweeps both manifest.tmp and .stage_* symlinks via unlinkat without touching ../manifest
    NSString *hostileStage = [valDir stringByAppendingPathComponent:@".stage_hostile_link"];
    CHECK(symlink("../manifest", hostileStage.UTF8String) == 0, "plant .stage_hostile_link -> ../manifest");
    Cache *valSweep = cacheOpen((__bridge void *)dev, &valCfg, why);
    CHECK(valSweep != NULL, "val reopen with manifest.tmp/.stage symlinks failed: %s", why);
    CHECK(cacheStats(valSweep).orphans == 2, "expected 2 symlinks swept as orphans, got %llu",
          (unsigned long long)cacheStats(valSweep).orphans);
    cacheClose(valSweep);
    CHECK(lstat(hostileTmp.UTF8String, &sb) != 0 && errno == ENOENT, "manifest.tmp symlink should be unlinked");
    CHECK(lstat(hostileStage.UTF8String, &sb) != 0 && errno == ENOENT, ".stage_hostile_link symlink should be unlinked");
    CHECK(snapshotsEqual(prodSnapBefore, snapshotDirFiles(prodDir, YES, NULL)),
          "orphan sweep of symlinks touched ../manifest");

    // Uncreatable writable prod dir (under a regular file) must fail closed, not silently fall back to memory-only
    NSString *blockerFile = [root stringByAppendingPathComponent:@"blocker_file"];
    CHECK([@"x" writeToFile:blockerFile atomically:YES encoding:NSUTF8StringEncoding error:nil], "write blocker_file");
    NSString *uncreatableProd = [blockerFile stringByAppendingPathComponent:@"child_cache"];
    CacheConfig badUncreatable = {.version = CACHE_VERSION, .flags = 0, .dir = uncreatableProd.UTF8String};
    CHECK(cacheOpen((__bridge void *)dev, &badUncreatable, why) == NULL, "uncreatable writable prod dir must fail closed");

    // The symlink alias/validate must still be refused now that prod/validate exists.
    NSString *absAliasVal2 = [[root stringByAppendingPathComponent:@"alias"] stringByAppendingPathComponent:@"validate"];
    CacheConfig badAbsAlias2 = {.version = CACHE_VERSION, .flags = CACHE_SHADER_VALIDATION, .dir = absAliasVal2.UTF8String};
    CHECK(cacheOpen((__bridge void *)dev, &badAbsAlias2, why) == NULL, "alias/validate must fail closed even when prod/validate exists");

    // Inspect validation manifest header
    NSData *valMan = [NSData dataWithContentsOfFile:[valDir stringByAppendingPathComponent:@"manifest"]];
    CHECK(valMan != nil && valMan.length >= sizeof(TestManHead) + 32, "val manifest missing");
    TestManHead vmh;
    memcpy(&vmh, valMan.bytes, sizeof vmh);
    CHECK(vmh.magic == 0x564e5831u, "val manifest magic mismatch: 0x%x", vmh.magic);
    CHECK(memcmp(vmh.identity, expValId, 32) == 0, "val manifest identity mismatch");

    // Re-open validation cache RW & RO and verify archive hits with MTLShaderValidationEnabled
    [dev resetRecords];
    Cache *val2 = cacheOpen((__bridge void *)dev, &valCfg, why);
    CHECK(val2 != NULL, "val reopen failed: %s", why);
    CHECK(cachePipelineEx(val2, &dCompute, NULL, why) != NULL, "val2 compute hit failed: %s", why);
    CHECK(cachePipelineEx(val2, &dRender, NULL, why) != NULL, "val2 render hit failed: %s", why);
    CHECK(cachePipelineEx(val2, &dMesh, NULL, why) != NULL, "val2 mesh hit failed: %s", why);
    CacheStats vs2 = cacheStats(val2);
    CHECK(vs2.archive_hits == 3 && vs2.compiled == 0 && vs2.stale == 0 && vs2.orphans == 0,
          "val2 expected 3 archive hits / 0 compiles, got hits=%llu compiled=%llu stale=%llu orphans=%llu",
          (unsigned long long)vs2.archive_hits, (unsigned long long)vs2.compiled,
          (unsigned long long)vs2.stale, (unsigned long long)vs2.orphans);
    cacheClose(val2);

    CacheConfig valRoCfg = valCfg;
    valRoCfg.flags = CACHE_SHADER_VALIDATION | CACHE_READ_ONLY;
    Cache *valRo = cacheOpen((__bridge void *)dev, &valRoCfg, why);
    CHECK(valRo != NULL, "val RO reopen failed: %s", why);
    CHECK(cachePipelineEx(valRo, &dCompute, NULL, why) != NULL, "valRo compute hit failed");
    CacheStats vsRo = cacheStats(valRo);
    CHECK(vsRo.read_only == 1 && vsRo.archive_hits == 1 && vsRo.compiled == 0, "valRo stats mismatch");
    cacheClose(valRo);

    // Verify prod files inside <prod> remained untouched AND prod reopen hits all 3 shards without deleting validate/
    NSDictionary<NSString *, FileSnap *> *prodSnapAfterVal = snapshotDirFiles(prodDir, YES, NULL);
    CHECK(snapshotsEqual(prodSnapBefore, prodSnapAfterVal), "prod cache files changed after validate/ writes");

    [dev resetRecords];
    Cache *prod2 = cacheOpen((__bridge void *)dev, &prodCfg, why);
    CHECK(prod2 != NULL, "prod reopen failed: %s", why);
    CHECK(cachePipelineEx(prod2, &dCompute, NULL, why) != NULL, "prod2 compute hit failed: %s", why);
    CHECK(cachePipelineEx(prod2, &dRender, NULL, why) != NULL, "prod2 render hit failed: %s", why);
    CHECK(cachePipelineEx(prod2, &dMesh, NULL, why) != NULL, "prod2 mesh hit failed: %s", why);
    CacheStats ps2 = cacheStats(prod2);
    CHECK(ps2.archive_hits == 3 && ps2.compiled == 0 && ps2.stale == 0 && ps2.orphans == 0 && ps2.manifest_bad == 0,
          "prod2 expected 3 hits / 0 compiles / 0 orphans, got hits=%llu comp=%llu stale=%llu orphans=%llu",
          (unsigned long long)ps2.archive_hits, (unsigned long long)ps2.compiled,
          (unsigned long long)ps2.stale, (unsigned long long)ps2.orphans);
    cacheClose(prod2);
    CHECK(lstat([valDir stringByAppendingPathComponent:@"manifest"].UTF8String, &sb) == 0,
          "prod reopen unexpectedly deleted <prod>/validate/manifest");

    // Test 4: CACHE_SPECIALIZE | CACHE_SHADER_VALIDATION sets MTLShaderValidationEnabled on base + variant
    [dev resetRecords];
    NSString *specValDir = [valDir stringByAppendingPathComponent:@"spec"];
    CacheConfig specCfg = {.version = CACHE_VERSION, .flags = CACHE_SHADER_VALIDATION | CACHE_SPECIALIZE,
                           .dir = specValDir.UTF8String, .seal_entries = 16};
    Cache *spec = cacheOpen((__bridge void *)dev, &specCfg, why);
    CHECK(spec != NULL, "spec val open failed: %s", why);
    CHECK(cachePipelineEx(spec, &dRender, NULL, why) != NULL, "spec val render failed: %s", why);
    CHECK(dev.compiled.count == 1 && dev.specialized.count == 1,
          "expected 1 base compile + 1 specialization, got %lu / %lu",
          (unsigned long)dev.compiled.count, (unsigned long)dev.specialized.count);
    CHECK(dev.compiled[0].hasOptions && dev.compiled[0].shaderValidation == MTLShaderValidationEnabled,
          "specialized base missing MTLShaderValidationEnabled");
    CHECK(dev.specialized[0].hasOptions && dev.specialized[0].shaderValidation == MTLShaderValidationEnabled,
          "specialized variant missing MTLShaderValidationEnabled");
    cacheClose(spec);

    // Test 5: refusal the other way round, a validation cache of another OS version is rebuilt, unknown flags, empty directory, FIFO or symlink as
    // manifest, memory only
    NSDictionary<NSString *, FileSnap *> *valSnapBefore = snapshotDirFiles(valDir, NO, NULL);
    usleep(15000);
    CacheConfig badProdOnVal = {.version = CACHE_VERSION, .flags = 0, .dir = valDir.UTF8String};
    CHECK(cacheOpen((__bridge void *)dev, &badProdOnVal, why) == NULL, "prod open on validate dir must fail closed");
    CacheConfig badProdRoOnVal = {.version = CACHE_VERSION, .flags = CACHE_READ_ONLY, .dir = valDir.UTF8String};
    CHECK(cacheOpen((__bridge void *)dev, &badProdRoOnVal, why) == NULL, "prod RO open on validate dir must fail closed");
    CHECK(snapshotsEqual(valSnapBefore, snapshotDirFiles(valDir, NO, NULL)), "validate dir mutated on refused prod open");

    // A validation manifest of another OS version: production refuses it, validation rebuilds it
    NSString *oldValDir = [root stringByAppendingPathComponent:@"old_val/validate"];
    CHECK([NSFileManager.defaultManager createDirectoryAtPath:oldValDir withIntermediateDirectories:YES attributes:nil error:nil],
          "mkdir old_val/validate");
    CHECK(writeSignedManifest([oldValDir stringByAppendingPathComponent:@"manifest"], 0x564e5831u, oldOsId),
          "write old-OS val manifest");
    CacheConfig badProdOldVal = {.version = CACHE_VERSION, .flags = 0, .dir = oldValDir.UTF8String};
    CHECK(cacheOpen((__bridge void *)dev, &badProdOldVal, why) == NULL, "prod must refuse old-OS val manifest");
    CacheConfig okOldVal = {.version = CACHE_VERSION, .flags = CACHE_SHADER_VALIDATION, .dir = oldValDir.UTF8String};
    Cache *oldVal = cacheOpen((__bridge void *)dev, &okOldVal, why);
    CHECK(oldVal != NULL, "val open on old-OS val manifest should rebuild: %s", why);
    CHECK(cacheStats(oldVal).stale == 1, "expected stale=1 on old-OS val rebuild");
    cacheClose(oldVal);

    // Unknown flags & empty dir
    CacheConfig badFlagCfg = {.version = CACHE_VERSION, .flags = 8, .dir = NULL};
    CHECK(cacheOpen((__bridge void *)dev, &badFlagCfg, why) == NULL, "unknown cache flags must fail closed");
    CacheConfig emptyDirCfg = {.version = CACHE_VERSION, .flags = 0, .dir = ""};
    CHECK(cacheOpen((__bridge void *)dev, &emptyDirCfg, why) == NULL, "empty dir string must fail closed");

    // Trailing slash on <prod>/validate/ works identically and hits archive
    NSString *valTrailing = [valDir stringByAppendingString:@"/"];
    CacheConfig valTrailCfg = valCfg;
    valTrailCfg.dir = valTrailing.UTF8String;
    Cache *valTrail = cacheOpen((__bridge void *)dev, &valTrailCfg, why);
    CHECK(valTrail != NULL, "val trailing-slash open failed: %s", why);
    CHECK(cachePipelineEx(valTrail, &dCompute, NULL, why) != NULL, "valTrail compute hit failed");
    CHECK(cacheStats(valTrail).archive_hits == 1 && cacheStats(valTrail).compiled == 0, "valTrail expected archive hit");
    cacheClose(valTrail);

    // APFS ignores case: <root>/apfs_case/Validate with a production manifest must be refused as "Validate" and as "validate".
    NSString *apfsParent = [root stringByAppendingPathComponent:@"apfs_case"];
    NSString *capValDir = [apfsParent stringByAppendingPathComponent:@"Validate"];
    NSString *lowValDir = [apfsParent stringByAppendingPathComponent:@"validate"];
    CHECK([NSFileManager.defaultManager createDirectoryAtPath:apfsParent withIntermediateDirectories:YES attributes:nil error:nil],
          "mkdir apfs_case");
    CHECK([NSFileManager.defaultManager copyItemAtPath:prodDir toPath:capValDir error:nil], "copy prod->apfs_case/Validate");
    NSDictionary<NSString *, FileSnap *> *capSnapBefore = snapshotDirFiles(capValDir, NO, NULL);
    usleep(15000);
    CacheConfig badCapVal = {.version = CACHE_VERSION, .flags = CACHE_SHADER_VALIDATION, .dir = capValDir.UTF8String};
    CHECK(cacheOpen((__bridge void *)dev, &badCapVal, why) == NULL, "capitalized Validate prod dir must fail closed");
    if (lstat(lowValDir.UTF8String, &ciSb) == 0) {
      CacheConfig badLowVal = {.version = CACHE_VERSION, .flags = CACHE_SHADER_VALIDATION, .dir = lowValDir.UTF8String};
      CHECK(cacheOpen((__bridge void *)dev, &badLowVal, why) == NULL, "lowercase validate alias of Validate prod dir must fail closed");
    }
    CHECK(snapshotsEqual(capSnapBefore, snapshotDirFiles(capValDir, NO, NULL)), "Validate dir mutated on refusal");

    // FIFO at <dir>/lock must not hang and degrades safely to read_only
    NSString *fifoLockDir = [root stringByAppendingPathComponent:@"fifo_lock/validate"];
    CHECK([NSFileManager.defaultManager createDirectoryAtPath:fifoLockDir withIntermediateDirectories:YES attributes:nil error:nil],
          "mkdir fifo_lock/validate");
    CHECK(mkfifo([fifoLockDir stringByAppendingPathComponent:@"lock"].UTF8String, 0644) == 0, "mkfifo lock");
    CacheConfig fifoLockCfg = {.version = CACHE_VERSION, .flags = CACHE_SHADER_VALIDATION, .dir = fifoLockDir.UTF8String};
    Cache *fifoLockC = cacheOpen((__bridge void *)dev, &fifoLockCfg, why);
    CHECK(fifoLockC != NULL && cacheStats(fifoLockC).read_only == 1, "FIFO lock must degrade to read_only without hanging");
    cacheClose(fifoLockC);

    // Symlink manifest & FIFO manifest fail closed immediately without blocking
    NSString *symManDir = [root stringByAppendingPathComponent:@"sym_man/validate"];
    CHECK([NSFileManager.defaultManager createDirectoryAtPath:symManDir withIntermediateDirectories:YES attributes:nil error:nil],
          "mkdir sym_man/validate");
    CHECK(symlink("/dev/null", [symManDir stringByAppendingPathComponent:@"manifest"].UTF8String) == 0, "symlink manifest");
    CacheConfig symManCfg = {.version = CACHE_VERSION, .flags = CACHE_SHADER_VALIDATION, .dir = symManDir.UTF8String};
    CHECK(cacheOpen((__bridge void *)dev, &symManCfg, why) == NULL, "symlink manifest must fail closed");

    NSString *fifoManDir = [root stringByAppendingPathComponent:@"fifo_man/validate"];
    CHECK([NSFileManager.defaultManager createDirectoryAtPath:fifoManDir withIntermediateDirectories:YES attributes:nil error:nil],
          "mkdir fifo_man/validate");
    CHECK(mkfifo([fifoManDir stringByAppendingPathComponent:@"manifest"].UTF8String, 0644) == 0, "mkfifo manifest");
    CacheConfig fifoManCfg = {.version = CACHE_VERSION, .flags = CACHE_SHADER_VALIDATION, .dir = fifoManDir.UTF8String};
    CHECK(cacheOpen((__bridge void *)dev, &fifoManCfg, why) == NULL, "FIFO manifest must fail closed without hanging");

    // CACHE_READ_ONLY on nonexistent dir must not create dir
    NSString *roNonExist = [root stringByAppendingPathComponent:@"ro_missing/validate"];
    CacheConfig roNonExistCfg = {.version = CACHE_VERSION, .flags = CACHE_SHADER_VALIDATION | CACHE_READ_ONLY, .dir = roNonExist.UTF8String};
    Cache *roMissing = cacheOpen((__bridge void *)dev, &roNonExistCfg, why);
    CHECK(roMissing != NULL && cacheStats(roMissing).read_only == 1, "RO missing val open failed: %s", why);
    cacheClose(roMissing);
    CHECK(lstat(roNonExist.UTF8String, &sb) != 0 && errno == ENOENT, "CACHE_READ_ONLY unexpectedly created missing dir");

    // Memory-only validation (dir == NULL)
    [dev resetRecords];
    CacheConfig memProdCfg = {.version = CACHE_VERSION, .flags = 0, .dir = NULL};
    CacheConfig memValCfg = {.version = CACHE_VERSION, .flags = CACHE_SHADER_VALIDATION, .dir = NULL};
    Cache *memProd = cacheOpen((__bridge void *)dev, &memProdCfg, why);
    Cache *memVal = cacheOpen((__bridge void *)dev, &memValCfg, why);
    CHECK(memProd != NULL && memVal != NULL, "memory-only open failed");
    CacheKey mkP = {0}, mkV = {0};
    CHECK(cacheKeyOf(memProdCfg.flags, &dCompute, &mkP) == 1 && cacheKeyOf(memValCfg.flags, &dCompute, &mkV) == 1, "mem cacheKeyOf failed");
    CHECK(memcmp(mkP.b, mkV.b, 32) != 0, "mem prod/val keys must differ");
    CHECK(cachePipelineEx(memVal, &dCompute, NULL, why) != NULL, "memVal compute failed");
    CHECK(dev.compiled.count == 1 && dev.compiled[0].hasOptions &&
          dev.compiled[0].shaderValidation == MTLShaderValidationEnabled,
          "memVal compile missing MTLShaderValidationEnabled");
    cacheClose(memProd);
    cacheClose(memVal);

    // Test 5b: what cachePipelineEx reports for each request (COMPILED / WAIT_HIT / MEM_HIT / ARCHIVE_HIT / FAIL)
    {
      NSString *outDir = [root stringByAppendingPathComponent:@"outcome_cache"];
      CacheConfig ocCfg = {.version = CACHE_VERSION, .flags = 0, .dir = outDir.UTF8String};
      Cache *oc1 = cacheOpen((__bridge void *)dev, &ocCfg, why);
      CHECK(oc1 != NULL, "outcome_cache open failed: %s", why);

      // Bad descriptor -> CACHE_OUTCOME_FAIL
      CacheDesc badDesc = {0};
      CacheOutcome coFail = CACHE_OUTCOME_COMPILED;
      CHECK(cachePipelineEx(oc1, &badDesc, &coFail, why) == NULL && coFail == CACHE_OUTCOME_FAIL,
            "bad desc must report CACHE_OUTCOME_FAIL (got %d)", (int)coFail);

      // Two threads compile the same key: one gets COMPILED, the other WAIT_HIT.
      dev.compileEntered = dispatch_semaphore_create(0);
      dev.compileRelease = dispatch_semaphore_create(0);
      __block void *p1 = NULL, *p2 = NULL;
      __block CacheOutcome co1 = CACHE_OUTCOME_FAIL, co2 = CACHE_OUTCOME_FAIL;
      dispatch_group_t grp = dispatch_group_create();
      dispatch_group_async(grp, dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
        char w1[160] = {0};
        p1 = cachePipelineEx(oc1, &dCompute, &co1, w1);
      });
      // Thread 2 starts when thread 1 is inside compile() and holds the slot.
      dispatch_semaphore_wait(dev.compileEntered, DISPATCH_TIME_FOREVER);
      dispatch_group_async(grp, dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
        char w2[160] = {0};
        p2 = cachePipelineEx(oc1, &dCompute, &co2, w2);
      });
      // cacheStats.requests == 2 means thread 2 has entered get() and waits on s->done.
      for (int spin = 0; spin < 2000 && cacheStats(oc1).requests < 2; spin++) usleep(1000);
      CHECK(cacheStats(oc1).requests == 2, "coalesced waiter did not enter get() while compile held");
      dispatch_semaphore_signal(dev.compileRelease);
      dispatch_group_wait(grp, DISPATCH_TIME_FOREVER);
      dev.compileEntered = nil;
      dev.compileRelease = nil;
      CHECK(p1 != NULL && p2 == p1, "concurrent cachePipelineEx returned mismatched/null PSO");
      CHECK(co1 == CACHE_OUTCOME_COMPILED && co2 == CACHE_OUTCOME_WAIT_HIT,
            "expected COMPILED(%d)+WAIT_HIT(%d), got co1=%d co2=%d",
            (int)CACHE_OUTCOME_COMPILED, (int)CACHE_OUTCOME_WAIT_HIT, (int)co1, (int)co2);

      // Immediate repeat -> CACHE_OUTCOME_MEM_HIT
      CacheOutcome coMem = CACHE_OUTCOME_FAIL;
      void *p3 = cachePipelineEx(oc1, &dCompute, &coMem, why);
      CHECK(p3 == p1 && coMem == CACHE_OUTCOME_MEM_HIT,
            "repeat lookup must report CACHE_OUTCOME_MEM_HIT (got %d)", (int)coMem);
      CHECK(cacheFlush(oc1) == 1, "outcome_cache flush failed");
      cacheClose(oc1);

      // Reopen from disk -> CACHE_OUTCOME_ARCHIVE_HIT
      Cache *oc2 = cacheOpen((__bridge void *)dev, &ocCfg, why);
      CHECK(oc2 != NULL, "outcome_cache reopen failed: %s", why);
      CacheOutcome coArch = CACHE_OUTCOME_FAIL;
      void *p4 = cachePipelineEx(oc2, &dCompute, &coArch, why);
      CHECK(p4 != NULL && coArch == CACHE_OUTCOME_ARCHIVE_HIT,
            "reopened shard lookup must report CACHE_OUTCOME_ARCHIVE_HIT (got %d)", (int)coArch);
      cacheClose(oc2);
    }

    {
      // Same-size corruption passes stat. Its SHA must still be checked
      // before calling Metal. A read-only miss must not change the manifest.
      NSString *dir = [root stringByAppendingPathComponent:@"outcome_cache"];
      CacheConfig cfg = {.version = CACHE_VERSION, .dir = dir.UTF8String, .flags = CACHE_READ_ONLY};
      NSString *file = nil;
      for (NSString *name in [NSFileManager.defaultManager contentsOfDirectoryAtPath:dir error:nil])
        if ([name hasSuffix:@".mtl4a"]) file = [dir stringByAppendingPathComponent:name];
      CHECK(file != nil, "missing test shard");
      NSMutableData *data = [NSMutableData dataWithContentsOfFile:file];
      CHECK(data.length > 8, "empty test shard");
      [dev resetRecords];
      Cache *ro = cacheOpen((__bridge void *)dev, &cfg, why);
      ((uint8_t *)data.mutableBytes)[data.length - 2] ^= 1;
      CHECK([data writeToFile:file atomically:YES], "failed to flip a shard byte");
      NSDictionary *snap = snapshotDirFiles(dir, NO, NULL);
      CHECK(ro && !cachePipelineWarm(ro, &dCompute, why), "damaged archive must miss");
      CHECK(!cachePipelineWarm(ro, &dCompute, why) && cacheStats(ro).corrupt_shards == 1,
            "rejected archive should be counted only once");
      CHECK(!dev.archives.count && !dev.compiled.count, "bad archive reached Metal or compiled on warm lookup");
      cacheClose(ro);
      CHECK(snapshotsEqual(snap, snapshotDirFiles(dir, NO, NULL)), "read-only recovery mutated the cache");

      cfg.flags = 0;
      Cache *repair = cacheOpen((__bridge void *)dev, &cfg, why);
      CHECK(repair && cacheStats(repair).corrupt_shards == 1 && cacheStats(repair).shards == 0,
            "checksum failure must be detected at open");
      CHECK(cachePipelineEx(repair, &dCompute, NULL, why), "damaged shard was not rebuilt");
      CHECK(cacheStats(repair).corrupt_shards == 1 && cacheStats(repair).compiled == 1, "bad repair counts");
      CHECK(cacheFlush(repair), "repair did not persist");
      cacheClose(repair);
      Cache *fixed = cacheOpen((__bridge void *)dev, &cfg, why);
      CHECK(fixed && cachePipelineWarm(fixed, &dCompute, why), "repaired shard should hit");
      CHECK(cacheStats(fixed).shards == 1 && cacheStats(fixed).entries == 1, "stale shard remained indexed");
      cacheClose(fixed);
    }

    // Test 6: --neg behavioral negative control against cache.m's production-manifest guard inside eligible validate/
    if (negMode) {
      // The manifest check of cache.m, in a validate/ directory (fake_prod/validate) with a real production manifest and shard: without it cacheOpen
      // would succeed and wipe the shard.
      CacheConfig forbiddenCfg = {.version = CACHE_VERSION, .flags = CACHE_SHADER_VALIDATION, .dir = fakeValDir.UTF8String};
      char negWhy[160] = {0};
      Cache *forbidden = cacheOpen((__bridge void *)dev, &forbiddenCfg, negWhy);
      BOOL fakeIntact = snapshotsEqual(fakeSnapBefore, snapshotDirFiles(fakeValDir, NO, NULL));
      int caught = (forbidden == NULL && fakeIntact && strstr(negWhy, "production shader cache") != NULL);
      if (forbidden) cacheClose(forbidden);
      [NSFileManager.defaultManager removeItemAtPath:root error:nil];
      if (caught) {
        fprintf(stderr, "NEG_CONTROL_CAUGHT: cacheOpen refused prod manifest inside eligible validate/ (%s); prod shards intact\n", negWhy);
        return 1; // Exit 1 only when --neg caught the production-manifest guard violation
      }
      fprintf(stderr, "FAIL neg_control_missed (forbidden=%p intact=%d why='%s')\n", (void *)forbidden, (int)fakeIntact, negWhy);
      return 2;
    }

    [NSFileManager.defaultManager removeItemAtPath:root error:nil];
    printf("test_cache_isolation: PASS (%d assertions, 0 GPU calls)\n", g_checks);
    return 0;
  }
}

int main(int argc, char **argv) {
  int negMode = 0;
  for (int i = 1; i < argc; i++) {
    if (!strcmp(argv[i], "--neg")) negMode = 1;
    else {
      fprintf(stderr, "usage: %s [--neg]\n", argv[0]);
      return 2;
    }
  }
  return runTests(negMode);
}
