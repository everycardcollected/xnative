// Pack shaders the engine refuses: the reason that is logged and counted, and the state a row ends a run in.
//   test_pack_refused [PACK]            the reasons, on real rows of the pack (no GPU work, no pipeline)
//   test_pack_refused --masked PACK     when the version with the 2x2 fade mask runs, on every row of the pack
//   test_pack_refused --limits [PACK]   every compute row built through the engine's own pipeline cache : which ones
//                                       PACK_LIMITS_CACHE=<own folder> keeps them on disk; a second run then reads them from the archive.
//                                       does the thread limit or SIMD width check of execPipelineEx refuse? Compiles, dispatches nothing.
#import "shader_pack.h"
#include "xn_short_pixels.h"
#include "xn_tex_fence.h"
#include "xn_heavy_on.h"
#import <CommonCrypto/CommonDigest.h>
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)
static uint32_t n(XNPackedStage *p, XNPackWhy w) { return atomic_load(&p->refused[w]); }
static uint64_t hex(NSString *s) { return strtoull(s.UTF8String, NULL, 16); }

// The masked version: only for a row that has one, and only where the translation without the mask is what the row was made against.
static int masked(XNShaderPack *pack, NSArray *rows, NSDictionary *mask) {
  static const char junk[16] = "not the row's";
  const CacheStage own = {junk, sizeof junk, NULL}, none = {0};
  NSMutableString *sha = [NSMutableString string]; unsigned char d[32]; CC_SHA256(junk, sizeof junk, d);
  for (int i = 0; i < 32; i++) [sha appendFormat:@"%02x", d[i]];
  unsigned with = 0, without = 0, out = 0;
  for (NSDictionary *r in rows) {
    const uint64_t h = hex(r[@"guest_hash"]);
    CacheStage t = {junk, sizeof junk, "x"};
    if (!mask[r[@"guest_hash"]]) {
      XNPackedStage *got = [pack applyMasked:&t plain:own guest:h];
      CHECK(![pack hasMasked:h] && !got && t.lib == junk); without++; continue;
    }
    XNPackedStage *p = [pack row:h stage:@"ps"];
    if (!p) { out++; continue; }   // left out on purpose
    CHECK(p->masked.length && [pack hasMasked:h] && ![p->masked isEqual:p->library]);
    XNPackedStage *other = [pack applyMasked:&t plain:own guest:h], *nothing = [pack applyMasked:&t plain:none guest:h];
    CHECK(!other && !nothing && t.lib == junk);
    NSString *was = p->stockSHA; p->stockSHA = sha;
    XNPackedStage *fits = [pack applyMasked:&t plain:own guest:h]; p->stockSHA = was;
    CHECK(fits == p && t.lib == p->masked.bytes && t.bytes == p->masked.length); with++;
  }
  CHECK(with && without && ![pack hasMasked:1]);
  printf("test_pack_refused --masked: PASS, %u rows with a masked version, %u without, %u left out\n", with, without, out);
  return 0;
}

int main(int argc, char **argv) { @autoreleasepool {
  setvbuf(stderr, NULL, _IOLBF, 0);
  BOOL limits = argc > 1 && !strcmp(argv[1], "--limits");
  const BOOL mask = argc > 1 && !strcmp(argv[1], "--masked");
  const int at = 1 + (limits || mask);
  const char *dir = argc > at ? argv[at] : "data/shader-packs/r87_2_less";
  id<MTLDevice> dev = MTLCreateSystemDefaultDevice(); CHECK(dev);
  setenv("XNATIVE_SHORT_FAR", "0", 1); setenv("XNATIVE_SHORT_BURNT", "0", 1); setenv("XNATIVE_SHORT_PLANTS", "0", 1); setenv("XNATIVE_SHORT_EVENING", "0", 1);
  setenv("XNATIVE_SHORT_MORE", "0", 1);   // the shaders that take our shorter route (xn_short_pixels.h) have their own check at the end
  XNShaderPack *pack = [XNShaderPack load:dir device:dev];
  NSArray *rows = [NSJSONSerialization JSONObjectWithData:[NSData dataWithContentsOfFile:[@(dir) stringByAppendingString:@"/pack.json"]] options:0 error:nil];
  CHECK(rows.count);
  if (mask) {
    NSData *m = [NSData dataWithContentsOfFile:[@(dir) stringByAppendingString:@"/masked.json"]]; CHECK(m && !pack->fallbacks);
    return masked(pack, rows, [NSJSONSerialization JSONObjectWithData:m options:0 error:nil]);
  }
  if (limits) {
    char why[160] = "";
    Cache *cache = cacheOpen((__bridge void *)dev, &(CacheConfig){.version = CACHE_VERSION, .dir = getenv("PACK_LIMITS_CACHE")}, why);
    if (!cache) { fprintf(stderr, "FAIL cache: %s\n", why); return 1; }
    unsigned from[5] = {0}, built = 0, larger = 0, refused = 0, failed = 0;
    for (NSDictionary *row in rows) @autoreleasepool {
      if (![row[@"stage"] isEqual:@"cs"]) continue;
      XNPackedStage *p = [pack row:hex(row[@"guest_hash"]) stage:@"cs"]; CHECK(p);
      const uint32_t *g = p->replaceGroup[0] ? p->replaceGroup : p->group;
      CacheDesc c = {.kind = CACHE_COMPUTE, .compute = {p->library.bytes, p->library.length, p->entry.UTF8String}, .group = {g[0], g[1], g[2]}};
      CacheOutcome oc; id<MTLComputePipelineState> s = (__bridge id)cachePipelineEx(cache, &c, &oc, why);
      const uint64_t threads = (uint64_t)g[0] * g[1] * g[2];
      if (!s) { failed++; xnPackPipelineRefused(p, nil, NO, threads, 0, 0, 0); continue; }
      built++; from[oc]++; larger += p->replaceGroup[0] != 0;
      if (threads > s.maxTotalThreadsPerThreadgroup) { refused++; xnPackPipelineRefused(p, nil, YES, threads, s.maxTotalThreadsPerThreadgroup, s.threadExecutionWidth, 0); }
    }
    printf("compute rows: %u built (%u with a larger group than ours), %u refused for the thread limit, %u not built\n", built, larger, refused, failed);
    printf("from: compiled %u, archive on disk %u, memory %u\n", from[CACHE_OUTCOME_COMPILED], from[CACHE_OUTCOME_ARCHIVE_HIT], from[CACHE_OUTCOME_MEM_HIT]);
    cacheClose(cache);
    return 0;
  }
  XNPackedStage *msc = [pack row:0x26f88459a02a8ac6ull stage:@"cs"], *msl = nil, *ps = [pack row:0xb62eddf5a86df7e7ull stage:@"ps"];
  for (NSDictionary *r in rows) if (!msl && [r[@"route"] isEqual:@"msl"] && [r[@"stage"] isEqual:@"cs"]) msl = [pack row:hex(r[@"guest_hash"]) stage:@"cs"];
  CHECK(msc && msl && ps && ![pack row:0x26f88459a02a8ac6ull stage:@"ps"] && ![pack row:1 stage:@"cs"]);
  uint8_t junk[8] = "MTLB...";
  CacheStage t = {junk, sizeof junk, "x"};
  DxilAbi abi = {0}; abi.n_res_heap = 1; abi.res_heap[0].kind = DX_BIND_SRV; abi.res_heap[0].comp_ty = 3;
#define APPLY(row, st, a) CHECK(![pack apply:&t guest:hex(row->guest) stage:st abi:a bytes:(a) ? sizeof abi : 0 group:row->group] && t.lib == junk)
  const DxilAbi *none = NULL;
  APPLY(msc, @"ps", &abi);  CHECK(n(msc, XN_PW_STAGE) == 1);
  APPLY(msc, @"cs", none);  CHECK(n(msc, XN_PW_NO_ABI) == 1);
  APPLY(msc, @"cs", &abi);  CHECK(n(msc, XN_PW_FORMATS) == 1);
  APPLY(msc, @"cs", &abi);  CHECK(n(msc, XN_PW_FORMATS) == 2);          // counted, not logged again
  abi.res_heap[0] = (DxilResEntry){.kind = DX_BIND_TYPED_SRV};          // a typed buffer without a format counts too
  APPLY(msc, @"cs", &abi);  CHECK(n(msc, XN_PW_FORMATS) == 3);
  abi.res_heap[0].atomic_u32 = 1;
  APPLY(msc, @"cs", &abi);  CHECK(n(msc, XN_PW_ABI) == 1);
  APPLY(msl, @"cs", &abi);  CHECK(n(msl, XN_PW_HAS_ABI) == 1);
  APPLY(msl, @"cs", none);  CHECK(n(msl, XN_PW_STOCK) == 1);
  CHECK(atomic_load(&pack->fallbacks) == 8);
  xnPackPipelineRefused(msc, nil, YES, 64, 32, 32, 32); CHECK(n(msc, XN_PW_THREADS) == 1 && !n(msc, XN_PW_SIMD));
  xnPackPipelineRefused(nil, ps, YES, 0, 0, 0, 32);     CHECK(n(ps, XN_PW_PARTNER) == 1);
  xnPackPipelineRefused(msl, nil, YES, 32, 32, 16, 32); CHECK(n(msl, XN_PW_SIMD) == 1);
  XNPackedStage *d = [pack row:0xa403e76ec4754f54ull stage:@"cs"]; CHECK(d && d->indirect && !d->anyIndirect);
  const MTLSize g = MTLSizeMake(d->group[0], d->group[1], d->group[2]), one = MTLSizeMake(1, 1, 1);
  xnPackDispatchRefused(d, YES, YES, g, one, 1); CHECK(n(d, XN_PW_RUN_VERTICES) == 1);
  xnPackDispatchRefused(d, NO, NO, g, one, 1);   CHECK(n(d, XN_PW_RUN_INDIRECT) == 1);
  xnPackDispatchRefused(d, NO, YES, g, one, 2);  CHECK(n(d, XN_PW_RUN_SPLIT) == 1);
  xnPackDispatchRefused(d, NO, YES, one, one, 1); CHECK(n(d, XN_PW_RUN_GROUP) == 1);
  atomic_fetch_add(&ps->fits, 1); atomic_fetch_add(&ps->uses, 5); atomic_fetch_add(&msc->ours, 9);
  [pack summary];
  // Rows left out by hand: exactly these are gone, whatever stands around them in the list, and nothing else.
  // Rows left out: the list in shader_pack.m, exactly those, and with XNATIVE_PACK_LEAVE_OUT exactly the named ones on top.
  static const uint64_t LISTED[] = {0x63837d69223ba7ddull, 0xca29e9772ae6cf15ull, 0x2f6b569e2d5bc92eull, 0xa0ca56593b37d593ull, 0xef9010674592c1ecull, 0x11f4c2e622f76405ull, 0xc9a5c4ef2c7e64b8ull};   // kLeftOut, then the wrong marks (xn_pack_marks.h)
  const unsigned nlisted = sizeof LISTED / sizeof *LISTED;
  setenv("XNATIVE_PACK_ALL", "1", 1);
  XNShaderPack *all = [XNShaderPack load:dir device:dev];    // the list ignored
  setenv("XNATIVE_PACK_LEAVE_OUT", "0000000000000001,26f88459a02a8ac6,b62eddf5a86df7e7", 1);
  XNShaderPack *named = [XNShaderPack load:dir device:dev];
  unsetenv("XNATIVE_PACK_ALL");
  XNShaderPack *both = [XNShaderPack load:dir device:dev];
  unsetenv("XNATIVE_PACK_LEAVE_OUT");
  unsigned gone = 0, gone_named = 0, gone_both = 0, fenced = 0;
  for (NSDictionary *r in rows) {
    const uint64_t h = hex(r[@"guest_hash"]);
    if (xnTexFence(h)) {   // xn_tex_fence.h: the pack's file has no fence, so no switch brings it back
      CHECK(![all containsGuest:h] && ![pack containsGuest:h] && ![named containsGuest:h] && ![both containsGuest:h]); fenced++; continue;
    }
    CHECK([all containsGuest:h]);
    gone += ![pack containsGuest:h]; gone_named += ![named containsGuest:h]; gone_both += ![both containsGuest:h];
  }
  for (unsigned i = 0; i < nlisted; i++) CHECK([all containsGuest:LISTED[i]] && ![pack containsGuest:LISTED[i]] && [named containsGuest:LISTED[i]] && ![both containsGuest:LISTED[i]]);
  CHECK(![named containsGuest:0x26f88459a02a8ac6ull] && ![named containsGuest:0xb62eddf5a86df7e7ull]);
  CHECK(fenced && gone == nlisted && gone_named == 2 && gone_both == nlisted + 2);
  printf("left out: %u of %lu rows by the list, 2 more by name, %u always (no fence)\n", gone, (unsigned long)rows.count, fenced);
  // The mark in image descriptors. All three wrong rows are known by their file, and only they.
  unsigned wrong = 0;
  for (NSDictionary *r in rows) {
    const BOOL is = xnPackWrongMark([r[@"sha256"] UTF8String]) != NULL; wrong += is;
    CHECK(is == (hex(r[@"guest_hash"]) == LISTED[2] || hex(r[@"guest_hash"]) == LISTED[3] || hex(r[@"guest_hash"]) == LISTED[4]));
  }
  CHECK(wrong == 3 && !pack->wrongMarks && all->wrongMarks == 3 && all->wrongFirst);
  // Also without our ray versions as the first choice a0ca is refused: ours is then the fallback, which traces the Metal scene (kXnRtOwn).
  setenv("XNATIVE_RT_SHADOW_FIX", "off", 1);
  XNShaderPack *off = [XNShaderPack load:dir device:dev];
  unsetenv("XNATIVE_RT_SHADOW_FIX");
  CHECK(![off containsGuest:LISTED[3]] && ![off containsGuest:LISTED[2]] && ![off containsGuest:LISTED[4]] && !off->wrongMarks);
  // Planted: a small pack with the file of 2f6b under a name that no list has, the same as a ray shader that we have no version of, and a good row.
  NSString *small = [NSTemporaryDirectory() stringByAppendingPathComponent:[NSUUID UUID].UUIDString];
  NSFileManager *fm = NSFileManager.defaultManager;
  CHECK([fm createDirectoryAtPath:small withIntermediateDirectories:YES attributes:nil error:nil]);
  NSMutableArray *few = [NSMutableArray array];
  NSArray *plant = @[@[@"2f6b569e2d5bc92e", @"00c0ffee00c0ffee"], @[@"2f6b569e2d5bc92e", @"44296406395575e3"], @[@"26f88459a02a8ac6", @"26f88459a02a8ac6"]];
  for (NSArray *x in plant) for (NSDictionary *r in rows) if ([r[@"guest_hash"] isEqual:x[0]]) {
    NSMutableDictionary *row = [r mutableCopy]; row[@"guest_hash"] = x[1]; [few addObject:row];
    CHECK(([[NSData dataWithContentsOfFile:[NSString stringWithFormat:@"%s/%@.metallib", dir, x[0]]] writeToFile:[NSString stringWithFormat:@"%@/%@.metallib", small, x[1]] atomically:NO]));
  }
  CHECK(few.count == 3 && [[NSJSONSerialization dataWithJSONObject:few options:0 error:nil] writeToFile:[small stringByAppendingString:@"/pack.json"] atomically:NO]);
  // 4429: with XNATIVE_HEAVY=1 there is a version of our own (kXnRtNative), without it the pack's row is the lesser fault and stays, counted. The switch is read once: main runs the test again with it.
  const BOOL heavy = xnHeavyOn();
  XNShaderPack *planted = [XNShaderPack load:small.UTF8String device:dev];
  CHECK(![planted containsGuest:0x00c0ffee00c0ffeeull] && [planted containsGuest:0x26f88459a02a8ac6ull]);
  CHECK([planted containsGuest:0x44296406395575e3ull] == !heavy && planted->wrongMarks == (heavy ? 0 : 1));
  [planted summary];
  // The corrected copy of a0ca is taken under the name whose original is refused.
  NSString *good = [small stringByAppendingString:@"/a0ca56593b37d593.metallib"];
  NSString *make = [NSString stringWithFormat:@"python3 -B tools/shaders/pack_marks.py '%s/a0ca56593b37d593.metallib' --fix '%@' > /dev/null", dir, good];
  CHECK(system(make.UTF8String) == 0);
  NSData *copy = [NSData dataWithContentsOfFile:good];
  unsigned char sum[CC_SHA256_DIGEST_LENGTH]; CC_SHA256(copy.bytes, (CC_LONG)copy.length, sum);
  NSMutableString *sha = [NSMutableString string]; for (unsigned i = 0; i < sizeof sum; i++) [sha appendFormat:@"%02x", sum[i]];
  for (NSDictionary *r in rows) if (hex(r[@"guest_hash"]) == LISTED[3]) {
    CHECK(![sha isEqual:r[@"sha256"]] && !xnPackWrongMark(sha.UTF8String) && xnPackWrongMark([r[@"sha256"] UTF8String]));
    NSMutableDictionary *row = [r mutableCopy]; row[@"sha256"] = sha;
    CHECK([[NSJSONSerialization dataWithJSONObject:@[row] options:0 error:nil] writeToFile:[small stringByAppendingString:@"/pack.json"] atomically:NO]);
  }
  XNShaderPack *fixed = [XNShaderPack load:small.UTF8String device:dev];
  CHECK([fixed containsGuest:LISTED[3]] && !fixed->wrongMarks);
  // A pack that goes by object numbers: its list has another name, and it alone counts.
  CHECK([fm moveItemAtPath:[small stringByAppendingString:@"/pack.json"] toPath:[small stringByAppendingString:@"/pack_number.json"] error:nil]);
  CHECK([[XNShaderPack load:small.UTF8String device:dev] containsGuest:LISTED[3]]);
  CHECK([@"[]" writeToFile:[small stringByAppendingString:@"/pack.json"] atomically:NO encoding:NSUTF8StringEncoding error:nil] && [[XNShaderPack load:small.UTF8String device:dev] containsGuest:LISTED[3]]);
  [fm removeItemAtPath:small error:nil];
  const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  for (NSDictionary *r in rows) wrong += xnPackWrongMark([r[@"sha256"] UTF8String]) != NULL;
  printf("wrong marks: 3 rows found, the planted one too; the look at %lu rows takes %.3f ms\n", (unsigned long)rows.count, (double)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0) * 1e-6);
  // The short shaders, on by default: exactly the rows among them are gone on top, no others.
  unsetenv("XNATIVE_SHORT_MORE"); unsetenv("XNATIVE_SHORT_FAR"); unsetenv("XNATIVE_SHORT_BURNT"); unsetenv("XNATIVE_SHORT_PLANTS");
  XNShaderPack *shorter = [XNShaderPack load:dir device:dev];
  unsigned gone_short = 0;
  for (NSDictionary *r in rows) {
    const uint64_t h = hex(r[@"guest_hash"]); BOOL is = NO;
    for (unsigned i = 0; i < sizeof kXnShortMore / sizeof *kXnShortMore; i++) is |= kXnShortMore[i] == h;
    is |= h == kXnShortFar[0] || h == kXnShortBurnt[0];
    for (unsigned i = 0; i < sizeof kXnShortPlants / sizeof *kXnShortPlants; i++) is |= kXnShortPlants[i] == h;
    CHECK([shorter containsGuest:h] == ([pack containsGuest:h] && !is)); gone_short += is;
  }
  CHECK(gone_short);
  printf("short shaders: %u of %zu have a row in the pack, exactly these are gone by default\n", gone_short, sizeof kXnShortMore / sizeof *kXnShortMore + 2 + sizeof kXnShortPlants / sizeof *kXnShortPlants);
  // XNATIVE_SHORT_EVENING was 0 up to here. Without it (the default) the rows of the first list go too, with 2 those of both.
  for (int both = 0; both < 2; both++) {
    if (both) setenv("XNATIVE_SHORT_EVENING", "2", 1); else unsetenv("XNATIVE_SHORT_EVENING");
    XNShaderPack *evening = [XNShaderPack load:dir device:dev]; unsigned gone_evening = 0;
    for (NSDictionary *r in rows) {
      const uint64_t h = hex(r[@"guest_hash"]); BOOL is = NO;
      for (unsigned i = 0; i < sizeof kXnShortEvening / sizeof *kXnShortEvening; i++) is |= kXnShortEvening[i] == h;
      for (unsigned i = 0; both && i < sizeof kXnShortEveningMore / sizeof *kXnShortEveningMore; i++) is |= kXnShortEveningMore[i] == h;
      CHECK([evening containsGuest:h] == ([shorter containsGuest:h] && !is)); gone_evening += is;
    }
    printf("evening shaders, %s: %u rows gone\n", both ? "both lists" : "by default", gone_evening);
  }
  // XNATIVE_SHORT_LAND: off by default and with 0, 1 the first list only, 2 both; no other shader changes.
  for (int v = -1; v < 3; v++) {
    if (v < 0) unsetenv("XNATIVE_SHORT_LAND"); else setenv("XNATIVE_SHORT_LAND", v == 0 ? "0" : v == 1 ? "1" : "2", 1);
    for (unsigned i = 0; i < sizeof kXnShortLand / sizeof *kXnShortLand; i++) CHECK(xnShortPixel(kXnShortLand[i]) == (v > 0));
    for (unsigned i = 0; i < sizeof kXnShortLandMore / sizeof *kXnShortLandMore; i++) CHECK(xnShortPixel(kXnShortLandMore[i]) == (v > 1));
    CHECK(xnShortPixel(kXnShortGround[0]) == xnShortGround());
  }
  unsetenv("XNATIVE_SHORT_LAND");
  // XNATIVE_SHORT_DEPTH: off by default and with 0, 1 the three.
  for (int v = -1; v < 2; v++) {
    if (v < 0) unsetenv("XNATIVE_SHORT_DEPTH"); else setenv("XNATIVE_SHORT_DEPTH", v ? "1" : "0", 1);
    for (unsigned i = 0; i < sizeof kXnShortDepth / sizeof *kXnShortDepth; i++) CHECK(xnShortPixel(kXnShortDepth[i]) == (v > 0));
    CHECK(xnShortPixel(kXnShortGround[0]) == xnShortGround());
  }
  unsetenv("XNATIVE_SHORT_DEPTH");
  // XNATIVE_SHORT_LEAVES: 1 and 2 the short form; the pack's rows are gone with each of them, and only then.
  for (int v = 0; v < 3; v++) {
    setenv("XNATIVE_SHORT_LEAVES", v == 0 ? "0" : v == 1 ? "1" : "2", 1);
    XNShaderPack *leaves = [XNShaderPack load:dir device:dev];
    for (unsigned i = 0; i < sizeof kXnShortLeaves / sizeof *kXnShortLeaves; i++) {
      CHECK(xnShortPixel(kXnShortLeaves[i]) == (v > 0));
      CHECK(!v || ![leaves containsGuest:kXnShortLeaves[i]]);
    }
  }
  unsetenv("XNATIVE_SHORT_LEAVES");
  if (!getenv("XNATIVE_HEAVY")) {
    setenv("XNATIVE_HEAVY", "1", 1);
    CHECK(system([NSString stringWithFormat:@"'%s' '%s' > /dev/null", argv[0], dir].UTF8String) == 0);
  }
  puts("test_pack_refused: PASS");
  return 0;
} }
