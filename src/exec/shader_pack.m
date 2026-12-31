#include "xn_pack_file.h"
#import "shader_pack.h"
#import <CommonCrypto/CommonDigest.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include "xn_audit.h"
#include "../gpuc/v2/access2.h"
#include "gpu_abi.h"
#include "xn_pack_marks.h"
#include "xn_rt_shaders.h"
#include "xn_tex_fence.h"
#include "xn_short_pixels.h"

// [AUDIT] stage code of a pack stage name ("cs" / "vs" / "ms" / "ps").
static uint32_t auditStage(id stage) {
  if (![stage isKindOfClass:NSString.class]) return XN_AUDIT_ST_N;
  if ([stage isEqual:@"cs"]) return XN_AUDIT_ST_CS;
  if ([stage isEqual:@"vs"]) return XN_AUDIT_ST_VS;
  if ([stage isEqual:@"ms"]) return XN_AUDIT_ST_MS;
  if ([stage isEqual:@"ps"]) return XN_AUDIT_ST_PS;
  return XN_AUDIT_ST_N;
}

// Copy at startup. Neither a manifest edit nor a file replacement can change an
// in-flight compile. File names are derived exclusively from validated hashes.
static NSData *readFile(int dir, const char *name, size_t limit) {
  int fd = openat(dir, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
  if (fd < 0) return nil;
  struct stat st;
  NSMutableData *data = nil;
  if (!fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_size > 0 && (uint64_t)st.st_size <= limit) {
    data = [NSMutableData dataWithLength:(NSUInteger)st.st_size];
    size_t at = 0;
    while (at < data.length) {
      ssize_t n = read(fd, (uint8_t *)data.mutableBytes + at, data.length - at);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) { data = nil; break; }
      at += n;
    }
  }
  close(fd);
  return data;
}

// File-backed read-only mmap for .metallib blobs so packed shaders live in clean
// evictable pages (0 MB malloc / phys_footprint / VM compression), including on
// external volumes where NSDataReadingMappedIfSafe falls back to malloc.
static NSData *readFileMapped(int dir, const char *name, size_t limit) {
  int fd = openat(dir, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
  if (fd < 0) return nil;
  struct stat st;
  NSData *data = nil;
  BOOL fallback = NO;
  if (!fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_size > 0 && (uint64_t)st.st_size <= limit) {
    size_t len = (size_t)st.st_size;
    void *p = mmap(NULL, len, PROT_READ, MAP_PRIVATE, fd, 0);
    if (p != MAP_FAILED) {
      data = [[NSData alloc] initWithBytesNoCopy:p length:len deallocator:^(void *ptr, NSUInteger l) {
        munmap(ptr, l);
      }];
      if (!data) munmap(p, len);
    } else {
      fallback = YES;
    }
  }
  close(fd);
  return fallback ? readFile(dir, name, limit) : data;
}

static NSString *digest(const void *bytes, size_t size) {
  if (!bytes || !size || size > UINT32_MAX) return nil;
  uint8_t sha[32]; char out[65];
  CC_SHA256(bytes, (CC_LONG)size, sha);
  for (int i = 0; i < 32; ++i) snprintf(out + 2*i, 3, "%02x", sha[i]);
  return @(out);
}

static BOOL validString(id s, NSUInteger n, const char *alphabet) {
  if (![s isKindOfClass:NSString.class] || [s length] != n) return NO;
  const char *p = [s UTF8String];
  return p && strlen(p) == n && strspn(p, alphabet) == n;
}

static BOOL positive(id n) {
  return [n isKindOfClass:NSNumber.class] && CFGetTypeID((__bridge CFTypeRef)n) != CFBooleanGetTypeID() &&
         [n doubleValue] > 0 && [n doubleValue] <= UINT32_MAX && [n doubleValue] == [n unsignedIntValue];
}

static BOOL nonNegUint(id n, uint32_t max_val, uint32_t *out) {
  if (![n isKindOfClass:NSNumber.class] || CFGetTypeID((__bridge CFTypeRef)n) == CFBooleanGetTypeID()) return NO;
  double dv = [n doubleValue];
  if (dv < 0.0 || dv > (double)max_val) return NO;
  uint32_t u = [n unsignedIntValue];
  if ((double)u != dv) return NO;
  if (out) *out = u;
  return YES;
}

static BOOL vector(id array, unsigned n, uint32_t *out) {
  if (![array isKindOfClass:NSArray.class] || [array count] != n) return NO;
  for (unsigned i = 0; i < n; i++) {
    if (!positive(array[i])) return NO;
    out[i] = [array[i] unsignedIntValue];
  }
  return YES;
}

@implementation XNPackedStage
- (BOOL)matchesTexture:(id<MTLTexture>)t slot:(uint32_t)i resource:(uint64_t)resource {
  return i < count && slots[i].format && t && t.gpuResourceID._impl == resource &&
         t.textureType == MTLTextureType2D && t.arrayLength == 1 && t.sampleCount == 1 &&
         t.pixelFormat == slots[i].format && t.width == slots[i].width &&
         t.height == slots[i].height && t.mipmapLevelCount == slots[i].levels;
}
- (BOOL)matchesDispatch:(BOOL)isIndirect group:(MTLSize)g grid:(MTLSize)n
              waveSplit:(uint32_t)split resourcesMatch:(BOOL)shape {
  // An exact MSL variant includes the translator's split-grid convention.
  return (anyIndirect || indirect == isIndirect) && (msl || split <= 1) && (!count || shape) &&
         g.width == group[0] && g.height == group[1] && g.depth == group[2] &&
         (!grid[0] || (n.width == grid[0] && n.height == grid[1] && n.depth == grid[2]));
}
@end

static const char *const kWhy[XN_PW_N][2] = {   // name for the summary, text with two numbers for the line
  [XN_PW_STAGE] = {"stage", "it is made for another stage"},
  [XN_PW_NO_ABI] = {"no-interface", "our version is Metal text without the converter's interface, which the row needs"},
  [XN_PW_HAS_ABI] = {"interface-kind", "our version has the converter's interface, the row is made for Metal text"},
  [XN_PW_FORMATS] = {"formats-open", "interface hash differs; %llu of our %llu image and typed buffer bindings have no fixed format (format facts missing or not applied yet)"},
  [XN_PW_ABI] = {"interface-hash", "interface hash differs although no format is open (%llu image and typed buffer bindings of %llu)"},
  [XN_PW_STOCK] = {"our-translation", "our translation is not the one the row was made against (ours %llu bytes)"},
  [XN_PW_GROUP] = {"group-size", "group size: ours has %llu threads, the row was made against %llu"},
  [XN_PW_BUILD] = {"build", "Metal did not build the pipeline"},
  [XN_PW_THREADS] = {"thread-limit", "it needs %llu threads a group, Metal allows this pipeline %llu"},
  [XN_PW_SIMD] = {"simd-width", "SIMD width %llu, needed %llu"},
  [XN_PW_PARTNER] = {"other-stage", "the pack version of the other stage in the pipeline was refused"},
  [XN_PW_RUN_VERTICES] = {"no-ray-scene", "this dispatch: it needs a ray scene with vertices"},
  [XN_PW_RUN_INDIRECT] = {"indirect", "this dispatch: indirect %llu, the row is made for %llu"},
  [XN_PW_RUN_GROUP] = {"dispatch-group", "this dispatch: group of %llu threads, the row is made for %llu"},
  [XN_PW_RUN_GRID] = {"dispatch-grid", "this dispatch: %llu groups, the row is made for %llu"},
  [XN_PW_RUN_SPLIT] = {"wave-split", "this dispatch: our waves are split in %llu"},
  [XN_PW_RUN_SHAPE] = {"resource-shape", "this dispatch: the bound resources do not have the sizes the row is made for"},
};
void xnPackRefused(XNPackedStage *p, XNPackWhy why, uint64_t a, uint64_t b) {
  if (!p || why <= XN_PW_NONE || why >= XN_PW_N || atomic_fetch_add_explicit(&p->refused[why], 1, memory_order_relaxed)) return;
  char text[200];
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wformat-nonliteral"
#pragma clang diagnostic ignored "-Wformat-extra-args"
  snprintf(text, sizeof text, kWhy[why][1], (unsigned long long)a, (unsigned long long)b);
#pragma clang diagnostic pop
  fprintf(stderr, "[SHADER_PACK] refused %s %s reason=%s: %s\n", p->stage.UTF8String, p->guest.UTF8String, kWhy[why][0], text);
}
void xnPackPipelineRefused(XNPackedStage *a, XNPackedStage *b, BOOL built, uint64_t threads, uint64_t limit, uint64_t width, uint32_t want) {
  // Metal does not say which of two stages it could not build: both get the reason. Threads and SIMD width belong to stage a.
  if (!built) { xnPackRefused(a, XN_PW_BUILD, 0, 0); xnPackRefused(b, XN_PW_BUILD, 0, 0); return; }
  if (threads > limit) xnPackRefused(a, XN_PW_THREADS, threads, limit);
  else xnPackRefused(a, XN_PW_SIMD, width, want);
  xnPackRefused(b, XN_PW_PARTNER, 0, 0);
}
void xnPackDispatchRefused(XNPackedStage *p, BOOL no_scene, BOOL indirect, MTLSize g, MTLSize n, uint32_t split) {
  const uint64_t have = (uint64_t)g.width * g.height * g.depth, want = (uint64_t)p->group[0] * p->group[1] * p->group[2];
  if (no_scene) xnPackRefused(p, XN_PW_RUN_VERTICES, 0, 0);   // the checks of matchesDispatch, in its order
  else if (!p->anyIndirect && p->indirect != indirect) xnPackRefused(p, XN_PW_RUN_INDIRECT, indirect, p->indirect);
  else if (!p->msl && split > 1) xnPackRefused(p, XN_PW_RUN_SPLIT, split, 0);
  else if (g.width != p->group[0] || g.height != p->group[1] || g.depth != p->group[2]) xnPackRefused(p, XN_PW_RUN_GROUP, have, want);
  else if (p->grid[0] && (n.width != p->grid[0] || n.height != p->grid[1] || n.depth != p->grid[2]))
    xnPackRefused(p, XN_PW_RUN_GRID, (uint64_t)n.width * n.height * n.depth, (uint64_t)p->grid[0] * p->grid[1] * p->grid[2]);
  else xnPackRefused(p, XN_PW_RUN_SHAPE, 0, 0);
}
// The state of a row at the end of a run: 0 used, 1 fits but never run, 2 never met (no pipeline of the game had this shader),
// 3 refused; *why is then the furthest reason.
static int rowState(XNPackedStage *p, uint32_t *why) {
  *why = XN_PW_NONE;
  for (uint32_t w = XN_PW_N; w-- > 1u;) if (atomic_load_explicit(&p->refused[w], memory_order_relaxed)) { *why = w; break; }
  if (atomic_load_explicit(&p->uses, memory_order_relaxed)) return 0;
  if (*why >= XN_PW_RUN_VERTICES) return 3;
  if (atomic_load_explicit(&p->fits, memory_order_relaxed)) return 1;
  return *why ? 3 : 2;
}

static NSData *readLibrary(int dir, NSString *name, id sha, XNPackedStage *p, MTLFunctionType type, id<MTLDevice> device, size_t *remaining) {
  NSData *lib = readFileMapped(dir, name.UTF8String, MIN(*remaining, 64u << 20));
  *remaining -= lib.length;
  if (lib.length < 4 || memcmp(lib.bytes, "MTLB", 4) || ![digest(lib.bytes, lib.length) isEqual:sha]) return nil;
  dispatch_data_t data = dispatch_data_create(lib.bytes, lib.length, dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{ (void)lib; });
  id<MTLFunction> fn = [[device newLibraryWithData:data error:NULL] newFunctionWithName:p->entry];
  return fn && fn.functionType == type ? lib : nil;
}

static XNPackedStage *parseStage(int dir, NSDictionary *row, id<MTLDevice> device, size_t *remaining) {
  if (![row isKindOfClass:NSDictionary.class]) return nil;
  NSArray *fields = @[@"guest_hash", @"stage", @"entry", @"sha256", @"stock_sha256", @"abi_sha256",
                      @"route", @"indirect", @"any_indirect", @"group", @"replace_group", @"grid", @"resources",
                      @"rt_vertices", @"rb_slot_mark", @"global_ro_proven", @"nb_access"];
  for (NSString *k in row) if (![fields containsObject:k]) return nil;
  const char *hex = "0123456789abcdef";
  NSDictionary *types = @{@"cs": @(MTLFunctionTypeKernel), @"ps": @(MTLFunctionTypeFragment),
                          @"ms": @(MTLFunctionTypeMesh), @"vs": @(MTLFunctionTypeVertex)};
  XNPackedStage *p = [XNPackedStage new];
  p->stage = row[@"stage"]; p->guest = row[@"guest_hash"]; p->entry = row[@"entry"];
  p->stockSHA = row[@"stock_sha256"]; p->librarySHA = row[@"sha256"];
  id route = row[@"route"] ?: @"msc";
  p->msl = [route isEqual:@"msl"];
  if (p->msl) {
    if (row[@"abi_sha256"] && row[@"abi_sha256"] != NSNull.null) return nil;
  } else {
    if (![route isEqual:@"msc"] || !validString(row[@"abi_sha256"], 64, hex)) return nil;
    p->abiSHA = row[@"abi_sha256"];
  }
  if (![p->stage isKindOfClass:NSString.class] || !types[p->stage] ||
      !validString(p->guest, 16, hex) ||
      !validString(p->stockSHA, 64, hex) || !validString(row[@"sha256"], 64, hex) ||
      ![p->entry isKindOfClass:NSString.class] || !p->entry.length || p->entry.length > 255 ||
      !validString(p->entry, p->entry.length, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_")) return nil;
  BOOL cs = [p->stage isEqual:@"cs"];
  if (cs || [p->stage isEqual:@"ms"]) {
    if (!vector(row[@"group"], 3, p->group)) return nil;
    if (row[@"replace_group"] && !vector(row[@"replace_group"], 3, p->replaceGroup)) return nil;
  } else if (row[@"group"] || row[@"replace_group"]) return nil;
  id vertices = row[@"rt_vertices"];
  if (vertices) {
    if (!cs || p->msl || CFGetTypeID((__bridge CFTypeRef)vertices) != CFBooleanGetTypeID()) return nil;
    p->rtVertices = [vertices boolValue];
  }
  id rbSlotMark = row[@"rb_slot_mark"];
  if (rbSlotMark) {
    if (!p->msl || CFGetTypeID((__bridge CFTypeRef)rbSlotMark) != CFBooleanGetTypeID()) return nil;
    p->rbSlotMark = [rbSlotMark boolValue];
  }
  id globalRoProven = row[@"global_ro_proven"];
  if (globalRoProven) {
    if (!cs || p->msl || CFGetTypeID((__bridge CFTypeRef)globalRoProven) != CFBooleanGetTypeID()) return nil;
    p->globalRoProven = [globalRoProven boolValue];
  }
  id nbAccess = row[@"nb_access"];
  if (nbAccess) {
    if (!cs || !p->msl || ![nbAccess isKindOfClass:NSDictionary.class]) return nil;
    NSDictionary *nba = (NSDictionary *)nbAccess;
    for (NSString *k in nba) {
      if (![k isEqual:@"mode"] && ![k isEqual:@"slots"]) return nil;
    }
    id mode = nba[@"mode"];
    id nbSlots = nba[@"slots"];
    if (![mode isKindOfClass:NSString.class] || ![nbSlots isKindOfClass:NSArray.class]) return nil;
    if ([mode isEqual:@"exact"]) p->packNbMode = 1u;
    else if ([mode isEqual:@"static_writes"]) p->packNbMode = 2u;
    else return nil;
    NSArray *arr = (NSArray *)nbSlots;
    if (arr.count > XN_PACK_NB_MAX_SLOTS) return nil;
    p->nPackSlots = (uint32_t)arr.count;
    for (uint32_t i = 0; i < p->nPackSlots; ++i) {
      id item = arr[i];
      if (![item isKindOfClass:NSArray.class] || [item count] != 4) return nil;
      uint32_t uw = 0, off = 0;
      if (!nonNegUint(item[0], 103u, &uw) || !nonNegUint(item[1], UINT32_MAX, &off) || (off & 3u) != 0u) return nil;
      id kind = item[2];
      id wr = item[3];
      if (![kind isKindOfClass:NSString.class] || CFGetTypeID((__bridge CFTypeRef)wr) != CFBooleanGetTypeID()) return nil;
      uint8_t op_cls = 0u;
      uint32_t extra_flags = 0u;
      if ([kind isEqual:@"cb"]) op_cls = (uint8_t)BIND_OP_CB;
      else if ([kind isEqual:@"buf"]) op_cls = (uint8_t)BIND_OP_BUFFER;
      else if ([kind isEqual:@"tbuf"]) { op_cls = (uint8_t)BIND_OP_BUFFER; extra_flags = XN_PACK_BIND_F_IDXEN_ONLY; }
      else if ([kind isEqual:@"view"]) op_cls = (uint8_t)BIND_OP_VIEW;
      else return nil;
      BOOL is_wr = [wr boolValue];
      if (op_cls == (uint8_t)BIND_OP_CB && is_wr) return nil;
      p->packSlots[i] = (ExecBindSlot){
        .user_word = (uint16_t)uw,
        .space = 0u,
        .opcode_class = op_cls,
        .first_byte = off,
        .flags = (is_wr ? (uint32_t)(BIND_F_READ | BIND_F_WRITE) : (uint32_t)BIND_F_READ) | extra_flags,
      };
    }
  }
  id indirect = row[@"indirect"];
  if (indirect) {
    if (!cs || CFGetTypeID((__bridge CFTypeRef)indirect) != CFBooleanGetTypeID()) return nil;
    p->indirect = [indirect boolValue];
  }
  id anyInd = row[@"any_indirect"];
  if (anyInd) {
    if (!cs || CFGetTypeID((__bridge CFTypeRef)anyInd) != CFBooleanGetTypeID()) return nil;
    p->anyIndirect = [anyInd boolValue];
  }
  if (row[@"grid"] && (!cs || p->indirect || p->anyIndirect || !vector(row[@"grid"], 3, p->grid))) return nil;
  NSArray *resources = row[@"resources"];
  if (resources) {
    if (!cs || p->msl || ![resources isKindOfClass:NSArray.class] || !resources.count || resources.count > DXIL_MAX_RES_HEAP) return nil;
    p->count = (uint32_t)resources.count;
    for (uint32_t i = 0; i < p->count; ++i) {
      if (positive(resources[i])) p->slots[i].bytes = [resources[i] unsignedIntValue];
      else {
        uint32_t v[4];
        if (!vector(resources[i], 4, v)) return nil;
        p->slots[i].format = v[0]; p->slots[i].width = v[1];
        p->slots[i].height = v[2]; p->slots[i].levels = v[3]; p->textures++;
      }
    }
  }
  const MTLFunctionType type = (MTLFunctionType)[types[p->stage] unsignedIntegerValue];
  p->library = readLibrary(dir, [p->guest stringByAppendingString:@".metallib"], row[@"sha256"], p, type, device, remaining);
  if (!p->library) return nil;
  return p;
}

// Rows whose pack version draws something wrong or is slower: they stay out, and our own translation runs. Each with its reason.
// XNATIVE_PACK_LEAVE_OUT=<hash>[,<hash>...] leaves out more, for a comparison. XNATIVE_PACK_ALL=1 ignores this list.
static const struct { uint64_t hash; const char *why; } kLeftOut[] = {
  // PS_Textured_Eight multiplies the light colour by the highlight in half precision without clamping the result.
  {0x63837d69223ba7ddull, "a bright highlight becomes infinite in 16 bits, the original has 32"},
  // gpucLightBeamsText avoids the pack shader's loop fences and per-pixel address loads.
  {0xca29e9772ae6cf15ull, "ours is faster: no full fences in its loops, addresses loaded once a draw"},
  // Cars, mesh shaders of the colour pass. When a car comes close the game gives it a camera depth pass (dbcda3c2, 70305b4b), but for 1 to 3 frames the colour pass still
  // plays these two. The pack's files do their arithmetic another way than our depth shaders, so parts of the paint fail the depth test: ragged black patches on the car.
  {0x11f4c2e622f76405ull, "black patches on cars that come close: its positions do not match the depth pass"},
  {0xc9a5c4ef2c7e64b8ull, "black patches on cars that come close: its positions do not match the depth pass"},
};
// Rows that look for another number in word 0 of an image descriptor than XN_DESC_IMAGE_W0 take textures as missing and read 0. They are known by their
// file, not by their shader (xn_pack_marks.h): a corrected copy, made by tools/shaders/pack_marks.py --fix, is taken.
_Static_assert(XN_PACK_MARKS_FOR == XN_DESC_IMAGE_W0, "the mark has changed: run tools/shaders/pack_marks.py PACK --header src/exec/xn_pack_marks.h");
const XnPackMark *xnPackWrongMark(const char *sha256) {
  for (size_t i = 0; sha256 && i < sizeof kPackMarks / sizeof *kPackMarks; i++) if (!strcmp(kPackMarks[i].sha256, sha256)) return &kPackMarks[i];
  return NULL;
}
// A ray shader that our translation does not build for the Metal scene hits nothing: the pack's version is then the lesser fault.
static BOOL oursCanRun(uint64_t hash) { return !xnRtShaderIndex(hash) || xnRtShadowFix(hash) || xnRtOwnText(hash); }
static BOOL packAll(void) { const char *all = getenv("XNATIVE_PACK_ALL"); return all && !strcmp(all, "1"); }
static const char *leftOut(uint64_t hash) {
  const char *more = getenv("XNATIVE_PACK_LEAVE_OUT");
  if (!hash) return NULL;
  if (xnTexFence(hash)) return "XNATIVE_TEX_FENCE: it reads back a pixel it has written, and the pack's file has no fence for that";
  if (xnShortPixel(hash)) return "XNATIVE_SHORT_PIXELS, XNATIVE_SHORT_GROUND, XNATIVE_SHORT_MORE, XNATIVE_SHORT_FAR, XNATIVE_SHORT_BURNT, XNATIVE_SHORT_PLANTS, XNATIVE_SHORT_EVENING, XNATIVE_SHORT_LAND, XNATIVE_SHORT_DEPTH: our converter route is shorter";
  if (!packAll() && oursCanRun(hash))
    for (size_t i = 0; i < sizeof kLeftOut / sizeof *kLeftOut; i++) if (kLeftOut[i].hash == hash) return kLeftOut[i].why;
  for (const char *s = more; s && *s;) {
    char *end = NULL;
    const uint64_t h = strtoull(s, &end, 16);
    if (end == s) break;
    if (h == hash) return "XNATIVE_PACK_LEAVE_OUT";
    s = *end ? end + 1 : end;
  }
  return NULL;
}

@implementation XNShaderPack {
  NSString *_dir;
  NSDictionary<NSNumber *, XNPackedStage *> *_entries;
  NSSet<NSString *> *_files;   // first 16 digits of the SHA-256 of every file read, those left out on purpose too
}
+ (instancetype)load:(const char *)dir device:(id<MTLDevice>)device {
  XNShaderPack *pack = [XNShaderPack new];
  pack->_dir = @(dir);
  NSMutableDictionary *entries = [NSMutableDictionary dictionary];
  NSMutableSet *duplicates = [NSMutableSet set];
  NSMutableSet<NSNumber *> *rowsRead = nil;
  int fd = open(dir, O_DIRECTORY | O_RDONLY | O_CLOEXEC);
  NSData *data = fd < 0 ? nil : readFile(fd, xnPackFile(dir), 4u << 20);
  NSArray *rows = data ? [NSJSONSerialization JSONObjectWithData:data options:0 error:NULL] : nil;
  if (![rows isKindOfClass:NSArray.class] || !rows.count || rows.count > 4096) {
    pack->fallbacks++;
    fprintf(stderr, "[SHADER_PACK] missing or invalid %s in %s\n", xnPackFile(dir), dir);
    xnAuditPackFallback(0, XN_AUDIT_ST_N, XN_AUDIT_PACK_INVALID);
  } else {
    size_t remaining = 512u << 20;
    for (NSUInteger i = 0; i < rows.count; i++) @autoreleasepool {
      XNPackedStage *p = parseStage(fd, rows[i], device, &remaining);
      NSNumber *key = p ? @(strtoull(p->guest.UTF8String, NULL, 16)) : nil;
      if (!p || !key.unsignedLongLongValue || entries[key] || [duplicates containsObject:key]) {
        if (key) { [duplicates addObject:key]; [entries removeObjectForKey:key]; }
        pack->fallbacks++;
        fprintf(stderr, "[SHADER_PACK] rejected entry %lu\n", (unsigned long)i);
        if (__builtin_expect(g_xn_audit_on, 0)) {   // the row's own guest hash / stage when it has them
          NSDictionary *row = [rows[i] isKindOfClass:NSDictionary.class] ? rows[i] : nil;
          id g = row[@"guest_hash"];
          xnAuditPackFallbackSlow([g isKindOfClass:NSString.class] ? strtoull([g UTF8String], NULL, 16) : 0,
                                  auditStage(row[@"stage"]), XN_AUDIT_PACK_REJECTED);
        }
      } else entries[key] = p;
    }
  }
  // masked.json, {guest hash: sha256 of <guest hash>.masked.metallib}: the versions with the 2x2 fade mask (tools/shaders/pack_mask.py). A file of its own,
  // because a build that does not know them would reject the whole row.
  NSData *mdata = entries.count ? readFile(fd, "masked.json", 1u << 20) : nil;
  NSDictionary *mask = mdata ? [NSJSONSerialization JSONObjectWithData:mdata options:0 error:NULL] : nil;
  if (mdata && ![mask isKindOfClass:NSDictionary.class]) { pack->fallbacks++; fprintf(stderr, "[SHADER_PACK] invalid masked.json in %s\n", dir); mask = nil; }
  size_t mleft = 64u << 20; unsigned masked = 0;
  for (NSString *g in mask) @autoreleasepool {
    XNPackedStage *p = entries[@(strtoull(g.UTF8String, NULL, 16))];
    if (p && p->msl && [p->stage isEqual:@"ps"] && [p->guest isEqual:g] && validString(mask[g], 64, "0123456789abcdef"))
      p->masked = readLibrary(fd, [g stringByAppendingString:@".masked.metallib"], mask[g], p, MTLFunctionTypeFragment, device, &mleft);
    if (p && p->masked) masked++;
    else { pack->fallbacks++; fprintf(stderr, "[SHADER_PACK] rejected version with a fade mask: %s\n", g.UTF8String); }
  }
  if (mask) fprintf(stderr, "[SHADER_PACK] versions with a fade mask: %u of %lu\n", masked, (unsigned long)mask.count);
  if (fd >= 0) close(fd);
  if (entries.count) rowsRead = [NSMutableSet setWithArray:entries.allKeys];
  NSMutableSet<NSString *> *files = [NSMutableSet set];
  for (XNPackedStage *p in entries.allValues) {
    [files addObject:[p->librarySHA substringToIndex:16]];
    NSString *const m = p->masked ? digest(p->masked.bytes, p->masked.length) : nil;
    if (m) [files addObject:[m substringToIndex:16]];
  }
  pack->_files = files;
  NSMutableArray<NSString *> *out = [NSMutableArray array];
  for (NSNumber *key in [entries.allKeys sortedArrayUsingSelector:@selector(compare:)]) {
    const char *why = leftOut(key.unsignedLongLongValue);
    if (!why) continue;
    XNPackedStage *p = entries[key];
    [out addObject:[NSString stringWithFormat:@"%@ %@ (%s)", p->stage, p->guest, why]];
    [entries removeObjectForKey:key];
  }
  if (out.count) fprintf(stderr, "[SHADER_PACK] left out on purpose, ours runs: %lu: %s\n", (unsigned long)out.count, [out componentsJoinedByString:@"; "].UTF8String);
  if (rowsRead) for (size_t i = 0; i < sizeof kLeftOut / sizeof *kLeftOut; i++)   // a wrong name in the list would silently change nothing
    if (![rowsRead containsObject:@(kLeftOut[i].hash)]) fprintf(stderr, "[SHADER_PACK] on the list to leave out, but not in this pack: %016llx\n", (unsigned long long)kLeftOut[i].hash);
  // The rows that look for a wrong mark, by the sha256 of their file: also in another pack, or under another name.
  for (NSNumber *key in entries.allKeys) {
    XNPackedStage *p = entries[key];
    const XnPackMark *m = xnPackWrongMark(p->librarySHA.UTF8String);
    if (!m) continue;
    const BOOL ours = oursCanRun(key.unsignedLongLongValue), stays = !ours || packAll();
    NSString *what = [NSString stringWithFormat:@"%@ %@ (%@) looks for the mark 0x%08x in image descriptors, we write 0x%08x: it reads every texture as 0", p->stage, p->guest, p->entry, m->mark, XN_DESC_IMAGE_W0];
    if (stays) { pack->wrongMarks++; if (!pack->wrongFirst) pack->wrongFirst = what; }
    else [entries removeObjectForKey:key];
    fprintf(stderr, "[SHADER_PACK] %s: %s. %s\n", stays ? "WRONG MARK" : "refused, wrong mark", what.UTF8String,
            !stays ? "Ours runs" : ours ? "It runs all the same: XNATIVE_PACK_ALL=1" : "It runs all the same: our version would trace an empty scene");
  }
  if (data && ![digest(data.bytes, data.length) isEqual:@(kPackMarksPack)])
    fprintf(stderr, "[SHADER_PACK] nobody has looked at the marks of this pack.json yet: tools/shaders/pack_marks.py\n");
  pack->_entries = [entries copy];
  for (XNPackedStage *stage in entries.allValues) pack->rtVertices |= stage->rtVertices;
  fprintf(stderr, "[SHADER_PACK] dir=%s loaded=%lu\n", dir, (unsigned long)entries.count);
  return pack;
}

- (void)sayCopies:(NSString *)folder {
  NSString *const text = [NSString stringWithContentsOfFile:[folder stringByAppendingPathComponent:@"pack_copies.tsv"] encoding:NSUTF8StringEncoding error:NULL];
  if (!text) { fprintf(stderr, "[SHADER_ALT] no pack_copies.tsv in %s: whether its copies fit this pack is not known\n", folder.UTF8String); return; }
  NSMutableSet<NSString *> *all = [NSMutableSet set], *lost = [NSMutableSet set];
  NSMutableArray<NSString *> *names = [NSMutableArray array];
  for (NSString *line in [text componentsSeparatedByString:@"\n"]) {
    NSArray<NSString *> *const c = [line componentsSeparatedByString:@"\t"];
    if ([line hasPrefix:@"#"] || c.count != 2u || c[1].length != 16u) continue;
    [all addObject:c[1]];
    if ([_files containsObject:c[1]]) continue;
    [lost addObject:c[1]]; [names addObject:c[0]];
  }
  fprintf(stderr, "[SHADER_ALT] %lu of %lu copies of pack shaders fit this pack%s%s\n", (unsigned long)(all.count - lost.count), (unsigned long)all.count,
          names.count ? ", MISSING (guest shader): " : "", [names componentsJoinedByString:@" "].UTF8String);
}

- (BOOL)containsGuest:(uint64_t)hash {
  return _entries[@(hash)] != nil;
}

- (XNPackedStage *)row:(uint64_t)hash stage:(NSString *)stage {
  XNPackedStage *p = hash ? _entries[@(hash)] : nil;
  return p && [p->stage isEqual:stage] ? p : nil;
}

- (XNPackedStage *)apply:(CacheStage *)target guest:(uint64_t)hash stage:(NSString *)stage
                     abi:(const DxilAbi *)abi bytes:(size_t)bytes group:(const uint32_t *)group {
  XNPackedStage *p = _entries[@(hash)];
  if (!p) return nil;
  BOOL layout = p->msl ? !abi && !bytes :
      abi && bytes == sizeof *abi && [p->abiSHA isEqual:digest(abi, bytes)] &&
      (!p->count || (abi->n_res_heap == p->count && !(abi->flags & DXIL_ABI_F_GLOBAL_HEAP)));
  if (![p->stage isEqual:stage] || !layout || ![p->stockSHA isEqual:digest(target->lib, target->bytes)] ||
      (p->group[0] && (!group || memcmp(group, p->group, sizeof p->group)))) {
    atomic_fetch_add_explicit(&fallbacks, 1, memory_order_relaxed);
    if (![p->stage isEqual:stage]) xnPackRefused(p, XN_PW_STAGE, 0, 0);
    else if (!layout) {
      uint64_t images = 0, open = 0;
      if (abi && bytes == sizeof *abi)
        for (uint32_t i = 0; i < abi->n_res_heap && i < DXIL_MAX_RES_HEAP; i++)
          switch (abi->res_heap[i].kind) {
            case DX_BIND_SRV: case DX_BIND_UAV: images++; open += abi->res_heap[i].comp_ty == 3; break;
            case DX_BIND_TYPED_SRV: case DX_BIND_TYPED_UAV: images++; open += !abi->res_heap[i].dim && !abi->res_heap[i].atomic_u32; break;
            default: break;
          }
      if (p->msl) xnPackRefused(p, XN_PW_HAS_ABI, 0, 0);
      else if (!abi || bytes != sizeof *abi) xnPackRefused(p, XN_PW_NO_ABI, 0, 0);
      else if (open) xnPackRefused(p, XN_PW_FORMATS, open, images);
      else xnPackRefused(p, XN_PW_ABI, images, abi->n_res_heap);
    } else if (![p->stockSHA isEqual:digest(target->lib, target->bytes)]) xnPackRefused(p, XN_PW_STOCK, target->bytes, 0);
    else xnPackRefused(p, XN_PW_GROUP, group ? (uint64_t)group[0] * group[1] * group[2] : 0, (uint64_t)p->group[0] * p->group[1] * p->group[2]);
    if (__builtin_expect(g_xn_audit_on, 0)) {   // the first failing check, in the order above
      const uint32_t why = ![p->stage isEqual:stage] ? XN_AUDIT_PACK_STAGE
                         : !layout ? XN_AUDIT_PACK_LAYOUT
                         : ![p->stockSHA isEqual:digest(target->lib, target->bytes)] ? XN_AUDIT_PACK_STOCK
                         : XN_AUDIT_PACK_GROUP;
      xnAuditPackFallbackSlow(hash, auditStage(stage), why);
    }
    return nil;
  }
  *target = (CacheStage){p->library.bytes, p->library.length, p->entry.UTF8String};
  return p;
}

- (BOOL)hasMasked:(uint64_t)hash { XNPackedStage *p = hash ? _entries[@(hash)] : nil; return p && p->masked; }

- (XNPackedStage *)applyMasked:(CacheStage *)target plain:(CacheStage)plain guest:(uint64_t)hash {
  XNPackedStage *p = hash ? _entries[@(hash)] : nil;
  if (!p || !p->masked || !plain.lib || ![p->stockSHA isEqual:digest(plain.lib, plain.bytes)]) return nil;
  *target = (CacheStage){p->masked.bytes, p->masked.length, p->entry.UTF8String};
  return p;
}

- (void)summary {
  unsigned cs = 0, ps = 0, ms = 0, vs = 0;
  // uses: draws and dispatches encoded with the pack's version. An indirect one counts even if the GPU then finds zero groups.
  unsigned states[4][4] = {{0}}, reasons[XN_PW_N][4] = {{0}}, ours[4] = {0};   // [..][cs, vs, ms, ps]
  for (XNPackedStage *p in _entries.allValues) {
    uint64_t n = atomic_load(&p->uses);
    static const char *const kState[4] = {"used", "fits-never-run", "never-met", "refused"};
    uint32_t why = 0; const int state = rowState(p, &why);
    const uint32_t st = auditStage(p->stage);
    if (st < 4u) { states[state][st]++; if (state == 3) reasons[why][st]++; }
    const uint64_t o = atomic_load(&p->ours);
    if (st < 4u && !n && o) ours[st]++;
    fprintf(stderr, "[SHADER_PACK] %s %s uses=%llu ours=%llu state=%s%s%s\n", p->stage.UTF8String, p->guest.UTF8String,
            (unsigned long long)n, (unsigned long long)o, kState[state], state == 3 ? " reason=" : "", state == 3 ? kWhy[why][0] : "");
    if (!n) continue;
    cs += [p->stage isEqual:@"cs"]; ps += [p->stage isEqual:@"ps"];
    ms += [p->stage isEqual:@"ms"]; vs += [p->stage isEqual:@"vs"];
  }
  fprintf(stderr, "[SHADER_PACK] rows cs/vs/ms/ps: used %u/%u/%u/%u, fits but never run %u/%u/%u/%u, never met in this run %u/%u/%u/%u, "
          "refused %u/%u/%u/%u; not used but the game ran our version %u/%u/%u/%u\n",
          states[0][0], states[0][1], states[0][2], states[0][3], states[1][0], states[1][1], states[1][2], states[1][3],
          states[2][0], states[2][1], states[2][2], states[2][3], states[3][0], states[3][1], states[3][2], states[3][3],
          ours[0], ours[1], ours[2], ours[3]);
  for (uint32_t w = 1; w < XN_PW_N; w++)
    if (reasons[w][0] | reasons[w][1] | reasons[w][2] | reasons[w][3])
      fprintf(stderr, "[SHADER_PACK] refused reason=%s: %u/%u/%u/%u\n", kWhy[w][0], reasons[w][0], reasons[w][1], reasons[w][2], reasons[w][3]);
  if (wrongMarks) fprintf(stderr, "[SHADER_PACK] ALARM: %u rows with a wrong mark were loaded, their textures are black. First: %s\n", wrongMarks, wrongFirst.UTF8String);
  fprintf(stderr, "[SHADER_PACK] dir=%s loaded=%lu active_cs=%u active_ps=%u active_ms=%u active_vs=%u fallbacks=%llu\n",
          _dir.UTF8String, (unsigned long)_entries.count, cs, ps, ms, vs, (unsigned long long)atomic_load(&fallbacks));
}
@end
BOOL xnPackProbeRaysFit(XNShaderPack *pack) {
  XNPackedStage *p = [pack row:XN_RT_SCREEN_PROBES stage:@"cs"];
  return p && [p->librarySHA isEqualToString:@XN_PROBE_RAYS_SHA];
}
