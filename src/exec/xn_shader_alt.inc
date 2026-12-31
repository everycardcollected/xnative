// Shaders swapped for changed copies while the game runs. For measuring only: nothing here acts without its variables.
//   XNATIVE_SHADER_ALT=<folder>[,<folder>[,<folder>]]   up to three sets of copies. In each, <first 16 hex digits of the SHA-256 of a library>.metallib is the changed copy of that library. Same
//                                     arguments, same entry point. The library is what the pipeline would have used: the pack's or ours.
//   set SHADER_ALT 0|1|2|3            draws and dispatches with the copies of that set, where it has one; 0: the libraries themselves (the start value)
//   XNATIVE_SHADER_ALT_DUMP=<folder>  writes every library a pipeline uses as <those 16 digits>.<guest hash>.<cs|vs|ms|ps>.metallib
//                                     A copy named <16 digits>.<lanes>.metallib is a mesh shader for groups of that many lanes: its draws ask for as many.
//                                     A copy named <16 digits>.<x>x<y>x<z>.metallib is a compute shader for groups of that size: its dispatches keep the number of groups and ask for that size.
//                                     A file "colours<n>" in a folder: that set only takes pipelines with at least n colour targets.
// Every pipeline with a copy exists once more per set from the first draw that asks for it. The extra ones are compiled on threads of their own;
// until one is ready its draws use the usual pipeline and are counted as late. They live until the end of the program. So: draw with every set
// in every view first, wait, then measure. Each change of the set logs what was drawn since the last one, and how much of it came late.
// An open game that answers many questions (tools/bench/xn_ask.py):
//   XNATIVE_SHADER_ALT_LIVE=<folder>  the sets are <folder>/1, /2 and /3, and may change while the game runs. Then every pipeline is remembered, not only those with a copy.
//   set SHADER_ALT_LOAD 1|2|3         reads that folder anew, away from the game's threads. Not the set drawn with at that moment: "set SHADER_ALT 0" and a few frames first.
//                                     Pipelines drawn with during the last second are compiled at once, others when a draw first asks for them. The log says
//                                     [SHADER_ALT] load <n> of set <k> ready: ... when every one of the first kind is done. Pipelines of the folder's earlier content stay in memory unused.
// Two more sets belong to the menu's row "Power lines" (WIRES, g_xn_wires): 1 draws with the copies of <folder>/thin, 2 with <folder>/bold, whatever SHADER_ALT says; 3, the menu's "Thin", is xn_wires_after.inc; 0, the start value, draws
// what the game draws. The folder: XNATIVE_WIRE_SHADERS, else data/shader-packs/wires_2; without it the row does nothing. NOT the exact picture: wires under a pixel come out unbroken and darker.
// Where such a pipeline has a copy in set 1, too (its pixel shader, say), it keeps that one: shader_alt_fill.
// One more set belongs to the row "Smooth road near cars" (SMOOTH_ROAD, g_xn_smooth_road; start value 0, or XNATIVE_SMOOTH_ROAD): 1 dispatches with the copies of XNATIVE_ROAD_SHADERS, else data/shader-packs/smooth_road_2,
// whatever SHADER_ALT says. One copy, of the time step of the bounced and the rough reflected light (guest aadfa55d): on what is no vehicle (stencil bit 0x40) and has little older light it takes the mean of 7 x 7
// neighbours on the same plane, in the new light and in the older bounced light. Where a pixel has few pictures behind it, the older bounced light is also
// pulled up to 80% towards that mean: else road out from under a car keeps its old dark light, with a jagged edge. NOT the exact picture, our own addition. 0.08 to 0.15 ms more (29 Dec 2026, one recorded picture replayed) and seen in one drive).
// It needs the pack r87_16_plain: there the shader is the game's own again. Until version 66 the pack's file smoothed the bounced light on road without older light (r87_10_number); that was taken out,
// so 0 is without any smoothing of ours. With an older pack the copy is not found and 1 does nothing.
// Without a pack there is no copy: our translator makes the program itself, xn_road_form.inc.
// Included once by exec_metal.m.
extern unsigned char *CC_SHA256(const void *data, uint32_t bytes, unsigned char *md);   // its header does not fit beside this file's macros
enum { SHADER_ALT_ASKED = 3, SHADER_ALT_WIRES = SHADER_ALT_ASKED, SHADER_ALT_ROAD = SHADER_ALT_WIRES + 2, XN_SHADER_ALT_SETS = SHADER_ALT_ROAD + 1, SHADER_ALT_JOBS = 8 };   // the sets SHADER_ALT names, then the two of WIRES, then SMOOTH_ROAD's
// How often each compute copy was picked, for the lines at the end of the log: a folder can hold a copy no pipeline ever asks for (27 Dec 2026: cloud class 3, where the pack's file plays).
typedef struct { char file[40]; uint64_t guest; unsigned set; _Atomic uint64_t runs, late; } ShaderAltCount;
typedef struct ShaderAltCell {
  ShaderAltCount *count[XN_SHADER_ALT_SETS];   // compute only
  _Atomic(void *) pipe[XN_SHADER_ALT_SETS]; uint8_t want[XN_SHADER_ALT_SETS]; _Atomic(void *) job[XN_SHADER_ALT_SETS]; uint32_t lanes[XN_SHADER_ALT_SETS];
  // Only with XNATIVE_SHADER_ALT_LIVE:
  uint32_t gen[XN_SHADER_ALT_SETS];   // under g_shader_alt_lock: a job of an earlier load must not put its pipeline here
  uint32_t seen;                      // g_shader_alt_epoch of the last draw or dispatch
  XnReadySets now;                    // READY_AT_FRAME, encoding thread: which copies this picture draws with
  struct ShaderAltCell *next;
  CacheDesc *base;                    // its libraries are kept to the end
  uint64_t guest[3]; uint32_t simd;
} ShaderAltCell;
uint32_t g_xn_shader_alt, g_xn_wires, g_xn_smooth_road;
// XNATIVE_WIRES: the value at the start, for who has not chosen in the menu.
__attribute__((constructor)) static void wires_env(void) { const char *v = getenv("XNATIVE_WIRES"); if (v && v[0] >= '0' && v[0] <= '3' && !v[1]) g_xn_wires = (uint32_t)(v[0] - '0'); }
__attribute__((constructor)) static void smooth_road_env(void) { const char *v = getenv("XNATIVE_SMOOTH_ROAD"); g_xn_smooth_road = v && !strcmp(v, "1"); }
static _Atomic uint64_t g_shader_alt_runs[2][1 + XN_SHADER_ALT_SETS];   // [compute][set drawn with, 0: the usual one], pipelines that have a copy in any set
static _Atomic uint64_t g_shader_alt_late[1 + XN_SHADER_ALT_SETS];
static _Atomic uint32_t g_shader_alt_ready, g_shader_alt_failed, g_shader_alt_pending, g_shader_alt_loading;
static NSOperationQueue *g_shader_alt_work;
static BOOL g_shader_alt_live;
static _Atomic(ShaderAltCell *) g_shader_alt_cells;
static uint32_t g_shader_alt_epoch;
static uint64_t g_shader_alt_kept_bytes;              // under g_shader_alt_lock
static __unsafe_unretained ExecMetal *g_shader_alt_dev;
static pthread_mutex_t g_shader_alt_load_mu = PTHREAD_MUTEX_INITIALIZER;
static NSString *g_shader_alt_dir[XN_SHADER_ALT_SETS], *g_shader_alt_dump;
static uint32_t g_shader_alt_colours[XN_SHADER_ALT_SETS];
static ShaderAltCount *g_shader_alt_counts[1024]; static unsigned g_shader_alt_counted;   // under g_shader_alt_lock
static NSDictionary<NSString *, NSNumber *> *g_shader_alt_names[XN_SHADER_ALT_SETS];   // a copy's 16 digits: its lanes, 0: as many as the usual one
static NSMutableDictionary<NSString *, NSData *> *g_shader_alt_libs;   // kept to the end: a CacheStage only borrows
static NSMutableDictionary<NSData *, NSData *> *g_shader_alt_kept;     // by SHA-256
static NSLock *g_shader_alt_lock;

// What is being compiled right now, so that a copy that never gets done has a name in the log.
static struct { uint64_t guest[3], since; unsigned set; } g_shader_alt_busy[SHADER_ALT_JOBS];   // under g_shader_alt_lock; since 0: free

// What stands between the 16 digits and ".metallib": "<lanes>" (mesh) as that number, "<x>x<y>x<z>" (compute) as SHADER_ALT_GROUP | x | y << 8 | z << 16; UINT32_MAX: neither, the file is no copy.
enum { SHADER_ALT_GROUP = 1u << 30 };
static uint32_t shader_alt_size(const char *t) {
  unsigned x = 0, y = 0, z = 0; int end = -1;
  if (sscanf(t, "%3ux%3ux%3u%n", &x, &y, &z, &end) == 3 && end == (int)strlen(t)) return x && y && z && x < 256u && y < 256u && z < 256u ? (uint32_t)SHADER_ALT_GROUP | x | y << 8 | z << 16 : UINT32_MAX;
  end = -1;
  return sscanf(t, "%4u%n", &x, &end) == 1 && end == (int)strlen(t) && x ? x : UINT32_MAX;
}
static NSDictionary<NSString *, NSNumber *> *shader_alt_read(NSString *dir) {
  NSMutableDictionary *names = [NSMutableDictionary new];
  for (NSString *f in [NSFileManager.defaultManager contentsOfDirectoryAtPath:dir error:nil])
    if (f.length == 25u && [f hasSuffix:@".metallib"]) { if (!names[[f substringToIndex:16]]) names[[f substringToIndex:16]] = @0; }
    else if (f.length > 26u && [f hasSuffix:@".metallib"] && [f characterAtIndex:16] == '.') {   // beside a copy without a size, this one counts; that one is for a GPU that splits groups another way (shader_alt_split)
      const uint32_t size = shader_alt_size([f substringWithRange:NSMakeRange(17, f.length - 26u)].UTF8String);
      if (size == UINT32_MAX) fprintf(stderr, "[SHADER_ALT] %s/%s: no size of a group, left out\n", dir.UTF8String, f.UTF8String); else names[[f substringToIndex:16]] = @(size);
    }
  return names;
}
// A folder with a file "colours<n>" is for pipelines with at least n colour targets.
static uint32_t shader_alt_least(NSString *dir) {
  uint32_t least = 0;
  for (uint32_t n = 1; n <= 8u; n++) if ([NSFileManager.defaultManager fileExistsAtPath:[dir stringByAppendingFormat:@"/colours%u", n]]) least = n;
  return least;
}
// Which guest shaders the first set has copies for (own_copies.tsv: guest, copy). One of them that asks with other bytes has lost its copies: the converter or the pack changed
// after the folder was made, and the game plays the slower usual shader without a word (28 Dec 2026: 678 of 1,812 after the helper pixels). Counted per guest, said at the end.
static NSMutableDictionary<NSNumber *, NSNumber *> *g_shader_alt_own;   // under g_shader_alt_lock: 0 not asked for, 1 lost, 2 a copy ran
static void shader_alt_own_read(NSString *dir) {
  NSString *const text = [NSString stringWithContentsOfFile:[dir stringByAppendingPathComponent:@"own_copies.tsv"] encoding:NSUTF8StringEncoding error:NULL];
  if (!text) { fprintf(stderr, "[SHADER_ALT] no own_copies.tsv in %s: lost copies of our own shaders are not counted\n", dir.UTF8String); return; }
  g_shader_alt_own = [NSMutableDictionary new];
  for (NSString *line in [text componentsSeparatedByString:@"\n"]) {
    NSArray<NSString *> *const c = [line componentsSeparatedByString:@"\t"];
    if (![line hasPrefix:@"#"] && c.count >= 2u && c[0].length == 16u) g_shader_alt_own[@(strtoull(c[0].UTF8String, NULL, 16))] = @0;
  }
}
static void shader_alt_own_asked(uint64_t guest, BOOL found) {   // under g_shader_alt_lock
  NSNumber *const was = g_shader_alt_own[@(guest)];
  if (was && was.intValue < (found ? 2 : 1)) g_shader_alt_own[@(guest)] = found ? @2 : @1;
}
static void shader_alt_own_say(void) {
  if (!g_shader_alt_own) return;
  unsigned ran = 0, lost = 0; NSMutableArray<NSString *> *const names = [NSMutableArray new];
  [g_shader_alt_lock lock];
  for (NSNumber *g in g_shader_alt_own) { const int v = g_shader_alt_own[g].intValue; ran += v == 2; if (v == 1) { lost++; if (names.count < 400u) [names addObject:[NSString stringWithFormat:@"%016llx", g.unsignedLongLongValue]]; } }
  [g_shader_alt_lock unlock];
  fprintf(stderr, "[SHADER_ALT] own shaders with copies: %u ran with theirs, %u LOST theirs%s%s\n", ran, lost, lost ? " (guest shader): " : "", [names componentsJoinedByString:@" "].UTF8String);
}
static BOOL shader_alt_on(void) {
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    const char *a = getenv("XNATIVE_SHADER_ALT"), *b = getenv("XNATIVE_SHADER_ALT_DUMP"), *live = getenv("XNATIVE_SHADER_ALT_LIVE");
    char three[3 * PATH_MAX + 16];
    if (live && *live && strlen(live) < PATH_MAX) {
      if (a && *a) fprintf(stderr, "[SHADER_ALT] XNATIVE_SHADER_ALT_LIVE is set, XNATIVE_SHADER_ALT counts for nothing\n");
      snprintf(three, sizeof three, "%s/1,%s/2,%s/3", live, live, live); a = three; g_shader_alt_live = YES;
    }
    if (b && *b) g_shader_alt_dump = @(b);
    static char match[1024]; if (!a && xnMatchShaders(match, sizeof match)) a = match;   // xn_match.h
    char wires[1024]; const BOOL wired = !g_shader_alt_live && xnWireShaders(wires, sizeof wires);   // xn_match.h
    char road[1024]; const BOOL smooth = !g_shader_alt_live && xnRoadShaders(road, sizeof road);
    if ((!a || !*a) && !wired && !smooth) return;
    g_shader_alt_libs = [NSMutableDictionary new]; g_shader_alt_kept = [NSMutableDictionary new]; g_shader_alt_lock = [NSLock new];
    g_shader_alt_work = [NSOperationQueue new]; g_shader_alt_work.maxConcurrentOperationCount = live && *live ? SHADER_ALT_JOBS : 5; g_shader_alt_work.qualityOfService = NSQualityOfServiceUserInitiated;
    unsigned k = 0;
    if (a && *a) for (NSString *dir in [@(a) componentsSeparatedByString:@","]) {
      if (k == SHADER_ALT_ASKED) { fprintf(stderr, "[SHADER_ALT] only %u sets, left out: %s\n", k, dir.UTF8String); continue; }
      NSDictionary *names = shader_alt_read(dir);
      g_shader_alt_colours[k] = shader_alt_least(dir);
      if (!k && !g_shader_alt_live) shader_alt_own_read(dir);
      g_shader_alt_names[k] = names; g_shader_alt_dir[k++] = dir;
      fprintf(stderr, "[SHADER_ALT] set %u: %lu copies in %s, for pipelines with at least %u colours\n", k, (unsigned long)names.count, dir.UTF8String, g_shader_alt_colours[k - 1u]);
    }
    if (smooth) {
      g_shader_alt_names[SHADER_ALT_ROAD] = shader_alt_read(@(road)); g_shader_alt_dir[SHADER_ALT_ROAD] = @(road);
      fprintf(stderr, "[SMOOTH_ROAD] %u: %lu copies in %s\n", g_xn_smooth_road, (unsigned long)g_shader_alt_names[SHADER_ALT_ROAD].count, road);
    }
    if (wired) for (k = SHADER_ALT_WIRES; k < SHADER_ALT_ROAD; k++) {
      NSString *const dir = [@(wires) stringByAppendingString:k == SHADER_ALT_WIRES ? @"/thin" : @"/bold"];
      g_shader_alt_names[k] = shader_alt_read(dir); g_shader_alt_dir[k] = dir;
      fprintf(stderr, "[WIRES] %u: %lu copies in %s%s\n", k - SHADER_ALT_WIRES + 1u, (unsigned long)g_shader_alt_names[k].count, dir.UTF8String, g_shader_alt_names[k].count ? "" : ": THIS CHOICE DOES NOTHING");
    }
  });
  return g_shader_alt_dir[0] || g_shader_alt_dir[SHADER_ALT_WIRES] || g_shader_alt_dir[SHADER_ALT_ROAD] || g_shader_alt_dump;
}
// A copy for larger groups shares one tile's work between SIMD groups and counts on this: threads 0 to 31 of a group are its first SIMD group, in order, 32 to 63 the second, and so on. Else its barriers could wait for ever.
// So the GPU is asked once per size of group, with 1,024 groups; if it splits them otherwise, the copies of that size stay out.
static BOOL shader_alt_split(id<MTLDevice> dev, uint32_t size) {
  static uint32_t known[8]; static BOOL good[8]; static unsigned n;
  static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
  pthread_mutex_lock(&mu);
  for (unsigned i = 0; i < n; i++) if (known[i] == size) { const BOOL g = good[i]; pthread_mutex_unlock(&mu); return g; }
  const uint32_t x = size & 255u, y = size >> 8 & 255u, z = size >> 16 & 255u, threads = x * y * z, groups = 1024u;
  const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  uint32_t right = 0u; BOOL ok = NO; NSError *err = nil;
  @autoreleasepool {
    NSString *const text = [NSString stringWithFormat:@"#include <metal_stdlib>\nusing namespace metal;\n"
      "kernel void split(device atomic_uint &right [[buffer(0)]], uint i [[thread_index_in_threadgroup]], uint g [[simdgroup_index_in_threadgroup]], uint l [[thread_index_in_simdgroup]], uint w [[threads_per_simdgroup]], uint3 p [[thread_position_in_threadgroup]]) {\n"
      "  if (w == 32 && g * 32 + l == i && i == p.x + %u * (p.y + %u * p.z)) atomic_fetch_add_explicit(&right, 1, memory_order_relaxed);\n}\n", x, y];
    id<MTLLibrary> const lib = [dev newLibraryWithSource:text options:nil error:&err];
    id<MTLFunction> const f = [lib newFunctionWithName:@"split"];
    id<MTLComputePipelineState> const p = f ? [dev newComputePipelineStateWithFunction:f error:&err] : nil;
    id<MTLBuffer> const b = [dev newBufferWithLength:4u options:MTLResourceStorageModeShared];
    if (p && b && p.maxTotalThreadsPerThreadgroup >= threads) {
      *(uint32_t *)b.contents = 0u;
      id<MTLCommandBuffer> const c = [[dev newCommandQueue] commandBuffer];
      id<MTLComputeCommandEncoder> const e = [c computeCommandEncoder];
      [e setComputePipelineState:p]; [e setBuffer:b offset:0 atIndex:0];
      [e dispatchThreadgroups:MTLSizeMake(groups, 1, 1) threadsPerThreadgroup:MTLSizeMake(x, y, z)];
      [e endEncoding]; [c commit]; [c waitUntilCompleted];
      if (c.status == MTLCommandBufferStatusCompleted) right = *(uint32_t *)b.contents; else err = c.error;
    }
    ok = right == threads * groups;
    fprintf(stderr, "[SHADER_ALT] groups of %ux%ux%u: %u of %u threads where the copies need them, %s (%.0f ms)%s%s\n", x, y, z, right, threads * groups, ok ? "their copies run" : "THEIR COPIES STAY OUT",
            (double)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0) * 1e-6, err ? ": " : "", err ? err.localizedDescription.UTF8String : "");
  }
  if (n < 8u) { known[n] = size; good[n++] = ok; }
  pthread_mutex_unlock(&mu);
  return ok;
}
static ShaderAltCount *shader_alt_count(NSString *path, uint64_t guest, unsigned set) {
  const char *const file = path.lastPathComponent.UTF8String;
  ShaderAltCount *c = NULL;
  [g_shader_alt_lock lock];
  for (unsigned i = 0; i < g_shader_alt_counted && !c; i++) if (g_shader_alt_counts[i]->set == set && g_shader_alt_counts[i]->guest == guest && !strcmp(g_shader_alt_counts[i]->file, file)) c = g_shader_alt_counts[i];
  if (!c && g_shader_alt_counted < 1024u && (c = calloc(1, sizeof *c))) { snprintf(c->file, sizeof c->file, "%s", file); c->guest = guest; c->set = set; g_shader_alt_counts[g_shader_alt_counted++] = c; }
  [g_shader_alt_lock unlock];
  return c;
}
// YES: s now names the copy.
static BOOL shader_alt_stage(id<MTLDevice> dev, CacheStage *s, uint64_t guest, const char *kind, unsigned set, uint32_t *lanes, ShaderAltCount **count) {
  if (!s->lib || !s->bytes) return NO;
  uint8_t h[32];
  CC_SHA256(s->lib, (uint32_t)s->bytes, h);
  NSString *name = [NSString stringWithFormat:@"%02x%02x%02x%02x%02x%02x%02x%02x", h[0], h[1], h[2], h[3], h[4], h[5], h[6], h[7]];
  if (g_shader_alt_dump && set == 0u) {
    NSString *p = [g_shader_alt_dump stringByAppendingFormat:@"/%@.%016llx.%s.metallib", name, (unsigned long long)guest, kind];
    if (access(p.fileSystemRepresentation, F_OK)) [[NSData dataWithBytesNoCopy:(void *)s->lib length:s->bytes freeWhenDone:NO] writeToFile:p atomically:YES];
  }
  [g_shader_alt_lock lock];
  NSNumber *const n = g_shader_alt_names[set][name];
  if (set == 0u) shader_alt_own_asked(guest, n != nil);
  [g_shader_alt_lock unlock];
  if (!n && g_shader_alt_colours[set]) {   // a set for every pipeline with that many colours: what it lacks keeps its usual shader in that arm, so say it
    static NSMutableSet *said; static dispatch_once_t once; dispatch_once(&once, ^{ said = [NSMutableSet new]; });
    NSString *const w = [NSString stringWithFormat:@"%u %@", set, name];
    [g_shader_alt_lock lock]; const BOOL new_ = ![said containsObject:w]; if (new_) [said addObject:w]; [g_shader_alt_lock unlock];
    if (new_) fprintf(stderr, "[SHADER_ALT] set %u has no copy of %s %s guest %016llx\n", set + 1u, kind, name.UTF8String, (unsigned long long)guest);
  }
  uint32_t size = n.unsignedIntValue;
  if (!n || (size && (!lanes || ((size & SHADER_ALT_GROUP) != 0u) != !strcmp(kind, "cs")))) return NO;
  if ((size & SHADER_ALT_GROUP) && !shader_alt_split(dev, size)) size = 0u;   // the copy without a size, where the folder has one
  NSString *path = size & SHADER_ALT_GROUP ? [g_shader_alt_dir[set] stringByAppendingFormat:@"/%@.%ux%ux%u.metallib", name, size & 255u, size >> 8 & 255u, size >> 16 & 255u]
                 : size ? [g_shader_alt_dir[set] stringByAppendingFormat:@"/%@.%u.metallib", name, size] : [g_shader_alt_dir[set] stringByAppendingFormat:@"/%@.metallib", name];
  [g_shader_alt_lock lock];
  NSData *lib = g_shader_alt_libs[path];
  if (!lib && (lib = [NSData dataWithContentsOfFile:path])) g_shader_alt_libs[path] = lib;
  [g_shader_alt_lock unlock];
  if (!lib.length) return NO;
  s->lib = lib.bytes; s->bytes = lib.length;
  if (lanes) *lanes = size;
  if (count) *count = shader_alt_count(path, guest, set);
  return YES;
}
// The second pipeline of `c`, retained; NULL: it does not fit.
static void *shader_alt_pipe(ExecMetal *d, const CacheDesc *c, const uint64_t guest[3], uint32_t simd, unsigned set) {
  const BOOL cs = c->kind == CACHE_COMPUTE, ms = c->kind == CACHE_MESH;
  char why[160] = "";
  CacheOutcome co = CACHE_OUTCOME_FAIL;
  int slot = -1;
  [g_shader_alt_lock lock];
  for (int i = 0; i < SHADER_ALT_JOBS && slot < 0; i++) if (!g_shader_alt_busy[i].since) slot = i;
  if (slot >= 0) { memcpy(g_shader_alt_busy[slot].guest, guest, sizeof g_shader_alt_busy[slot].guest); g_shader_alt_busy[slot].set = set; g_shader_alt_busy[slot].since = clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
  [g_shader_alt_lock unlock];
  xnProfSetSpecCompile(1);   // nobody waits for it: neither does the flush at the end of the game (one copy kept a game from ending for more than ten minutes)
  void *p = cachePipelineEx(d->cache, c, &co, why);
  xnProfSetSpecCompile(0);
  [g_shader_alt_lock lock];
  if (slot >= 0) g_shader_alt_busy[slot].since = 0;
  [g_shader_alt_lock unlock];
  id o = (__bridge id)p;
  const uint64_t threads = (uint64_t)c->group[0] * c->group[1] * c->group[2];
  if (p && ((cs && (threads > [o maxTotalThreadsPerThreadgroup] || (simd && [o threadExecutionWidth] != simd))) ||
            (ms && (threads > [o maxTotalThreadsPerMeshThreadgroup] || (simd && [o meshThreadExecutionWidth] != simd))))) {
    snprintf(why, sizeof why, "group of %llu threads or SIMD width does not fit", (unsigned long long)threads);
    p = NULL;
  }
  if (!p) {
    atomic_fetch_add(&g_shader_alt_failed, 1);
    fprintf(stderr, "[SHADER_ALT] set %u: %016llx %016llx: no second pipeline: %s\n", set, (unsigned long long)guest[cs ? 2 : 0], (unsigned long long)(cs ? 0 : guest[1]), why);
    return NULL;
  }
  resident_ensure(d, (id<MTLAllocation>)o, XN_LEDGER_PIPELINE);
  atomic_fetch_add(&g_shader_alt_ready, 1);
  return (void *)CFRetain(p);
}
// A copy that needs no memory of its own: a mapped file without a name, whose pages macOS may drop and read again. All libraries together are about 1 GB (ask-1).
static NSData *shader_alt_mapped(const void *p, size_t n) {
  char path[] = "/tmp/xnative-alt-XXXXXX";
  const int fd = mkstemp(path);
  if (fd >= 0) {
    unlink(path);
    size_t at = 0;
    ssize_t k = 1;
    while (at < n && (k = write(fd, (const char *)p + at, n - at)) > 0) at += (size_t)k;
    void *const m = at == n ? mmap(NULL, n, PROT_READ, MAP_PRIVATE, fd, 0) : MAP_FAILED;
    close(fd);
    if (m != MAP_FAILED) return [NSData dataWithBytesNoCopy:m length:n freeWhenDone:NO];   // kept to the end of the program
  }
  return [NSData dataWithBytes:p length:n];
}
// The caller's bytes and entry name are only borrowed for the call, and a job may run much later: each library is kept once, to the end.
static void shader_alt_keep(CacheStage *s) {
  if (s->name) s->name = !strcmp(s->name, "main0") ? "main0" : strdup(s->name);
  if (!s->lib || !s->bytes) return;
  uint8_t h[32];
  CC_SHA256(s->lib, (uint32_t)s->bytes, h);
  NSData *const key = [NSData dataWithBytes:h length:sizeof h];
  [g_shader_alt_lock lock];
  NSData *k = g_shader_alt_kept[key];
  if (!k) { g_shader_alt_kept[key] = k = g_shader_alt_live ? shader_alt_mapped(s->lib, s->bytes) : [NSData dataWithBytes:s->lib length:s->bytes]; g_shader_alt_kept_bytes += s->bytes; }
  [g_shader_alt_lock unlock];
  s->lib = k.bytes;
}
// Gives cell `all` (made here when NULL and there is a copy) the job that compiles its pipeline of set k.
static ShaderAltCell *shader_alt_fill(ExecMetal *d, const CacheDesc *base, const uint64_t gh[3], uint32_t simd, unsigned k, ShaderAltCell *all, uint32_t gen) {
  CacheDesc c = *base;
  const BOOL cs = c.kind == CACHE_COMPUTE, ms = c.kind == CACHE_MESH;
  BOOL any = NO;
  uint32_t lanes = 0, colours = 0;
  ShaderAltCount *count = NULL;
  for (uint32_t i = 0; i < c.targets && i < 8u; i++) colours += c.format[i] != 0u;
  if (colours < g_shader_alt_colours[k]) return all;
  if (cs) any = shader_alt_stage(d->device, &c.compute, gh[2], "cs", k, &lanes, &count);
  else {
    any = shader_alt_stage(d->device, ms ? &c.mesh : &c.vertex, gh[0], ms ? "ms" : "vs", k, ms ? &lanes : NULL, NULL);
    any |= shader_alt_stage(d->device, &c.fragment, gh[1], "ps", k, NULL, NULL);
  }
  if (any && !cs && k >= SHADER_ALT_WIRES && g_shader_alt_dir[0]) {   // the stage without a copy here takes set 1's, as it does while the row is off
    CacheStage *const geo = ms ? &c.mesh : &c.vertex; const CacheStage *const was = ms ? &base->mesh : &base->vertex;
    if (geo->lib == was->lib && !(ms && lanes)) (void)shader_alt_stage(d->device, geo, gh[0], ms ? "ms" : "vs", 0u, NULL, NULL);
    if (c.fragment.lib == base->fragment.lib) (void)shader_alt_stage(d->device, &c.fragment, gh[1], "ps", 0u, NULL, NULL);
  }
  if (!any || (!all && !(all = calloc(1, sizeof *all)))) return all;
  memcpy(all->guest, gh, sizeof all->guest);
  all->count[k] = count;
  if ((all->lanes[k] = lanes)) { const BOOL g = (lanes & SHADER_ALT_GROUP) != 0u; c.group[0] = g ? lanes & 255u : lanes; c.group[1] = g ? lanes >> 8 & 255u : 1u; c.group[2] = g ? lanes >> 16 & 255u : 1u; }
  CacheStage *st[] = {&c.compute, &c.vertex, &c.fragment, &c.object, &c.mesh};
  for (unsigned i = 0; i < 5u; i++) shader_alt_keep(st[i]);
  const uint64_t g0 = gh[0], g1 = gh[1], g2 = gh[2];
  ShaderAltCell *const cell = all;
  void (^job)(void) = ^{ @autoreleasepool {
    const uint64_t guest[3] = {g0, g1, g2};
    void *p = shader_alt_pipe(d, &c, guest, simd, k + 1u);
    [g_shader_alt_lock lock];
    if (cell->gen[k] == gen) {
      if (!p) __atomic_store_n(&cell->want[k], 0, __ATOMIC_RELAXED);   // it failed: from now on these count as usual ones, not as late
      atomic_store_explicit(&cell->pipe[k], p, memory_order_release);
    }
    [g_shader_alt_lock unlock];
    if (atomic_fetch_sub(&g_shader_alt_pending, 1) == 1u) fprintf(stderr, "[SHADER_ALT] no copy waits to be compiled, %u ready, %u failed\n", atomic_load(&g_shader_alt_ready), atomic_load(&g_shader_alt_failed));
  } };
  atomic_store_explicit(&all->job[k], (void *)CFBridgingRetain([job copy]), memory_order_release);
  __atomic_store_n(&all->want[k], 1u, __ATOMIC_RELEASE);
  return all;
}
static void shader_alt_pipes(ExecMetal *d, const CacheDesc *base, const ExecPipelineDesc *x, void **cell) {
  ShaderAltCell *all = NULL;
  const uint64_t gh[3] = {x->guest_hash[0], x->guest_hash[1], x->guest_hash[2]};
  if (g_shader_alt_live) {
    if (!(all = calloc(1, sizeof *all)) || !(all->base = malloc(sizeof *base))) { free(all); return; }
    *all->base = *base;
    CacheStage *st[] = {&all->base->compute, &all->base->vertex, &all->base->fragment, &all->base->object, &all->base->mesh};
    for (unsigned i = 0; i < 5u; i++) shader_alt_keep(st[i]);
    memcpy(all->guest, gh, sizeof gh); all->simd = x->simd; g_shader_alt_dev = d;
  }
  // One load at a time and no new pipeline in between: else a pipeline made during a load could miss it.
  if (g_shader_alt_live) pthread_mutex_lock(&g_shader_alt_load_mu);
  for (unsigned k = 0; k < XN_SHADER_ALT_SETS; k++)
    if (g_shader_alt_dir[k] || (g_shader_alt_dump && k == 0u)) all = shader_alt_fill(d, base, gh, x->simd, k, all, all ? all->gen[k] : 0u);
  if (g_shader_alt_live) {
    all->next = atomic_load(&g_shader_alt_cells);
    atomic_store(&g_shader_alt_cells, all);
    pthread_mutex_unlock(&g_shader_alt_load_mu);
  }
  *cell = all;
}
static void shader_alt_start(ShaderAltCell *c, unsigned k) {
  void *const job = atomic_exchange_explicit(&c->job[k], NULL, memory_order_acq_rel);
  if (job) { atomic_fetch_add(&g_shader_alt_pending, 1); [g_shader_alt_work addOperationWithBlock:(void (^)(void))CFBridgingRelease(job)]; }
}
static void *shader_alt_load_main(void *arg) { @autoreleasepool {
  static uint32_t loads;   // under g_shader_alt_load_mu
  const unsigned k = (unsigned)(uintptr_t)arg;
  const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  // The epoch first, then a second of frames: a cell that carries it now is one the present view draws with.
  const uint32_t epoch = __atomic_add_fetch(&g_shader_alt_epoch, 1u, __ATOMIC_RELAXED);
  usleep(1000000);
  pthread_mutex_lock(&g_shader_alt_load_mu);
  NSDictionary *const names = shader_alt_read(g_shader_alt_dir[k]);
  [g_shader_alt_lock lock];
  g_shader_alt_names[k] = names; g_shader_alt_colours[k] = shader_alt_least(g_shader_alt_dir[k]);
  for (NSString *path in g_shader_alt_libs.allKeys) if ([path hasPrefix:[g_shader_alt_dir[k] stringByAppendingString:@"/"]]) [g_shader_alt_libs removeObjectForKey:path];   // the same name may hold another copy now
  [g_shader_alt_lock unlock];
  const uint32_t n = ++loads;
  uint32_t all = 0, with = 0, left = 0;
  NSMutableArray<NSValue *> *mine = [NSMutableArray new];
  for (ShaderAltCell *c = atomic_load(&g_shader_alt_cells); c; c = c->next, all++) {
    void *old;
    [g_shader_alt_lock lock];
    const uint32_t gen = ++c->gen[k];
    __atomic_store_n(&c->want[k], 0, __ATOMIC_RELEASE);
    old = atomic_exchange(&c->pipe[k], NULL);
    [g_shader_alt_lock unlock];
    left += old != NULL;                                  // a frame on the GPU may still use it, so it stays
    void *const job = atomic_exchange(&c->job[k], NULL);
    if (job) CFRelease(job);
    c->lanes[k] = 0;
    shader_alt_fill(g_shader_alt_dev, c->base, c->guest, c->simd, k, c, gen);
    if (!__atomic_load_n(&c->want[k], __ATOMIC_ACQUIRE)) continue;
    with++;
    if (__atomic_load_n(&c->seen, __ATOMIC_RELAXED) < epoch) continue;
    [mine addObject:[NSValue valueWithPointer:c]]; shader_alt_start(c, k);
  }
  pthread_mutex_unlock(&g_shader_alt_load_mu);
  uint32_t ok = 0, bad = 0;
  for (NSValue *v in mine) {
    ShaderAltCell *const c = v.pointerValue;
    while (__atomic_load_n(&c->want[k], __ATOMIC_ACQUIRE) && !atomic_load(&c->pipe[k])) usleep(20000);
    if (atomic_load(&c->pipe[k])) ok++; else bad++;
  }
  [g_shader_alt_lock lock]; const uint64_t kept = g_shader_alt_kept_bytes; [g_shader_alt_lock unlock];
  fprintf(stderr, "[SHADER_ALT] load %u of set %u ready: %lu copies, %u of %u pipelines have one, %u in view compiled, %u failed, %u of earlier loads stay unused, %.0f MB of libraries kept, %.2f s\n", n, k + 1u,
          (unsigned long)names.count, with, all, ok, bad, left, (double)kept / 1048576.0, (double)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0) * 1e-9);
  atomic_fetch_sub(&g_shader_alt_loading, 1);
  return NULL;
} }
// From the control script, on the present thread. 0: refused, which stops the script.
int execShaderAltLoad(uint32_t set) {
  if (!shader_alt_on() || !g_shader_alt_live || !set || set > SHADER_ALT_ASKED || __atomic_load_n(&g_xn_shader_alt, __ATOMIC_RELAXED) == set) return 0;
  pthread_t t;
  atomic_fetch_add(&g_shader_alt_loading, 1);
  if (pthread_create(&t, NULL, shader_alt_load_main, (void *)(uintptr_t)(set - 1u))) { atomic_fetch_sub(&g_shader_alt_loading, 1); return 0; }
  pthread_detach(t);
  return 1;
}
// Copies not compiled yet that a draw asked for, and folders being read.
uint32_t execShaderAltWaiting(void) { return atomic_load(&g_shader_alt_pending) + atomic_load(&g_shader_alt_loading); }
// Copies compiled since the start: one that came and went between two looks of the script still shows here.
uint32_t execShaderAltMade(void) { return atomic_load(&g_shader_alt_ready) + atomic_load(&g_shader_alt_failed); }
static _Atomic uint32_t g_shader_alt_last;
static __attribute__((noinline)) void shader_alt_changed(uint32_t from, uint32_t to) {   // counts of draws and dispatches since the last change
  static _Atomic uint64_t ran0, late0;
  if (from >= 1u + XN_SHADER_ALT_SETS) return;
  uint64_t ran = 0, late = 0;
  for (unsigned c = 0; c < 2u; c++) for (unsigned k = 1; k <= XN_SHADER_ALT_SETS; k++) ran += atomic_load(&g_shader_alt_runs[c][k]);
  for (unsigned k = 1; k <= XN_SHADER_ALT_SETS; k++) late += atomic_load(&g_shader_alt_late[k]);
  const uint64_t r = ran - atomic_exchange(&ran0, ran), l = late - atomic_exchange(&late0, late);
  if (from) fprintf(stderr, "[SHADER_ALT] f3d=%llu set %u to %u: %llu with copies, %llu late, %u wait to be compiled\n", (unsigned long long)xnProf3dFrame(), from, to,
                    (unsigned long long)r, (unsigned long long)l, atomic_load(&g_shader_alt_pending));
  const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  [g_shader_alt_lock lock];
  for (unsigned i = 0; i < SHADER_ALT_JOBS; i++) {
    const uint64_t t = g_shader_alt_busy[i].since, *g = g_shader_alt_busy[i].guest;
    if (t && now - t > 20000000000ull) fprintf(stderr, "[SHADER_ALT] SLOW: set %u: %016llx %016llx %016llx compiles for %llu s\n", g_shader_alt_busy[i].set, (unsigned long long)g[0], (unsigned long long)g[1], (unsigned long long)g[2], (unsigned long long)((now - t) / 1000000000ull));
  }
  [g_shader_alt_lock unlock];
}
static _Thread_local uint32_t t_alt_force, t_alt_copies, t_alt_late;   // xn_pass_twice.inc: this thread's draws use set t_alt_force - 1 whatever the switch says; what came of it
static inline void *shader_alt_pick(void *usual, void *cell, unsigned compute) {
  if (__builtin_expect(!cell, 1)) return usual;
  ShaderAltCell *const c = cell;
  if (g_shader_alt_live) { const uint32_t e = __atomic_load_n(&g_shader_alt_epoch, __ATOMIC_RELAXED); if (__atomic_load_n(&c->seen, __ATOMIC_RELAXED) != e) __atomic_store_n(&c->seen, e, __ATOMIC_RELAXED); }
  if (__builtin_expect(t_alt_force != 0u, 0)) {
    const uint32_t k = t_alt_force - 2u;
    if (k >= XN_SHADER_ALT_SETS || !__atomic_load_n(&c->want[k], __ATOMIC_RELAXED)) return usual;
    void *const own = atomic_load_explicit(&c->pipe[k], memory_order_acquire);
    if (own) { t_alt_copies++; return own; }
    t_alt_late++;
    shader_alt_start(c, k);
    return usual;
  }
  uint32_t set = __atomic_load_n(&g_xn_shader_alt, __ATOMIC_RELAXED);
  uint32_t last = atomic_load_explicit(&g_shader_alt_last, memory_order_relaxed);
  if (__builtin_expect(last != set, 0) && atomic_compare_exchange_strong(&g_shader_alt_last, &last, set)) shader_alt_changed(last, set);
  const uint32_t wires = __atomic_load_n(&g_xn_wires, __ATOMIC_RELAXED);
  if (__builtin_expect(wires - 1u < SHADER_ALT_ROAD - SHADER_ALT_WIRES, 0) && __atomic_load_n(&c->want[SHADER_ALT_WIRES + wires - 1u], __ATOMIC_RELAXED)) set = SHADER_ALT_WIRES + wires;
  if (__builtin_expect(__atomic_load_n(&g_xn_smooth_road, __ATOMIC_RELAXED), 0) && __atomic_load_n(&c->want[SHADER_ALT_ROAD], __ATOMIC_RELAXED)) set = SHADER_ALT_ROAD + 1u;
  if (set - 1u >= XN_SHADER_ALT_SETS || !__atomic_load_n(&c->want[set - 1u], __ATOMIC_RELAXED)) { atomic_fetch_add_explicit(&g_shader_alt_runs[compute][0], 1, memory_order_relaxed); return usual; }
  void *const copy = atomic_load_explicit(&c->pipe[set - 1u], memory_order_acquire);
  const BOOL too_new = g_ready_pic && !xnReadySet(&c->now, g_ready_pic, set - 1u, copy != NULL) && copy;   // it came during this picture: from the next one on
  if (!copy || __builtin_expect(too_new, 0)) {
    atomic_fetch_add_explicit(&g_shader_alt_late[set], 1, memory_order_relaxed);
    if (c->count[set - 1u]) atomic_fetch_add_explicit(&c->count[set - 1u]->late, 1, memory_order_relaxed);
    if (too_new) g_ready_held[2]++; else shader_alt_start(c, set - 1u);
    return usual;
  }
  atomic_fetch_add_explicit(&g_shader_alt_runs[compute][set], 1, memory_order_relaxed);
  if (c->count[set - 1u]) atomic_fetch_add_explicit(&c->count[set - 1u]->runs, 1, memory_order_relaxed);
  return copy;
}
// How many lanes a group of this draw has with `pipe` (a dispatch: SHADER_ALT_GROUP and the three sizes); 0: as many as usual.
static inline uint32_t shader_alt_lanes(void *pipe, void *usual, void *cell) {
  if (__builtin_expect(!cell || pipe == usual, 1)) return 0;
  ShaderAltCell *const c = cell;
  for (unsigned k = 0; k < XN_SHADER_ALT_SETS; k++) if (c->lanes[k] && atomic_load_explicit(&c->pipe[k], memory_order_relaxed) == pipe) return c->lanes[k];
  return 0;
}
static void shader_alt_summary(void) {
  if (!g_shader_alt_dir[0] && !g_shader_alt_dir[SHADER_ALT_WIRES] && !g_shader_alt_dir[SHADER_ALT_ROAD]) return;
  unsigned long long r[2][1 + XN_SHADER_ALT_SETS];
  for (unsigned c = 0; c < 2u; c++) for (unsigned k = 0; k <= XN_SHADER_ALT_SETS; k++) r[c][k] = atomic_load(&g_shader_alt_runs[c][k]);
  shader_alt_own_say();
  fprintf(stderr, "[SHADER_ALT] %u second pipelines, %u failed; draws: usual %llu, set 1 %llu, set 2 %llu, set 3 %llu; dispatches: usual %llu, set 1 %llu, set 2 %llu, set 3 %llu\n",
          atomic_load(&g_shader_alt_ready), atomic_load(&g_shader_alt_failed), r[0][0], r[0][1], r[0][2], r[0][3], r[1][0], r[1][1], r[1][2], r[1][3]);
  fprintf(stderr, "[SHADER_ALT] late, drawn with the usual one because the copy was not compiled yet or failed: set 1 %llu, set 2 %llu, set 3 %llu; still waiting %u\n",
          (unsigned long long)atomic_load(&g_shader_alt_late[1]), (unsigned long long)atomic_load(&g_shader_alt_late[2]), (unsigned long long)atomic_load(&g_shader_alt_late[3]), atomic_load(&g_shader_alt_pending));
  if (g_shader_alt_dir[SHADER_ALT_WIRES]) fprintf(stderr, "[WIRES] draws: thin %llu, bold %llu; late: thin %llu, bold %llu\n", r[0][SHADER_ALT_WIRES + 1], r[0][SHADER_ALT_WIRES + 2],
          (unsigned long long)atomic_load(&g_shader_alt_late[SHADER_ALT_WIRES + 1]), (unsigned long long)atomic_load(&g_shader_alt_late[SHADER_ALT_WIRES + 2]));
  if (g_shader_alt_dir[SHADER_ALT_ROAD]) fprintf(stderr, "[SMOOTH_ROAD] dispatches %llu, late %llu\n", r[1][SHADER_ALT_ROAD + 1], (unsigned long long)atomic_load(&g_shader_alt_late[SHADER_ALT_ROAD + 1]));
  // One line for each compute copy a pipeline asked for, then the copies for groups of another size that none asked for.
  [g_shader_alt_lock lock];
  for (unsigned i = 0; i < g_shader_alt_counted; i++) {
    ShaderAltCount *const c = g_shader_alt_counts[i];
    fprintf(stderr, "[SHADER_ALT] cs %016llx set %u %s picked=%llu late=%llu\n", (unsigned long long)c->guest, c->set + 1u, c->file, (unsigned long long)atomic_load(&c->runs), (unsigned long long)atomic_load(&c->late));
  }
  for (unsigned k = 0; k < XN_SHADER_ALT_SETS; k++) for (NSString *name in g_shader_alt_names[k]) {
    const uint32_t size = g_shader_alt_names[k][name].unsignedIntValue; BOOL asked = NO;
    if (!(size & SHADER_ALT_GROUP)) continue;
    for (unsigned i = 0; i < g_shader_alt_counted && !asked; i++) asked = g_shader_alt_counts[i]->set == k && !strncmp(g_shader_alt_counts[i]->file, name.UTF8String, 16);
    if (!asked) fprintf(stderr, "[SHADER_ALT] cs set %u %s.%ux%ux%u NO PIPELINE ASKED FOR IT\n", k + 1u, name.UTF8String, size & 255u, size >> 8 & 255u, size >> 16 & 255u);
  }
  [g_shader_alt_lock unlock];
}
