// A ray shader whose pack version does not fit a dispatch runs our own version instead (kXnRtOwn, exec_metal.m).
// The bind for the pack's version has succeeded by then and has put its own arguments into the table. Our version must still find the
// block that every shader of ours reads first (gpuEnv: arguments, views, samplers, ray scenes), the same as when it is called directly.
// Without it no ray of the fallback can hit anything.
//
// test_ray_fallback 0 = for every shader of kXnRtOwn the fallback ran, read the same block as the direct call, and its rays hit the same
// test_ray_fallback --switch 0 = with a pack whose version fits, ours runs for exactly the shader whose bit of RAY_OWN is set (control scripts), with its
// arguments and hits, and the pack's version is back once the bit is cleared
// test_ray_fallback --row PACK STAGE 0 = the light probe rays (a403e76e) with a real shader pack folder and the entry STAGE (<key>.st, with <key>.st.classes
// beside it) of a cache: the pack's version is chosen once the version with fixed formats is installed, ours without it and with
// the bit of RAY_OWN. Indirect dispatches without groups: only the choice is tested, no ray is traced.
//
// The scene is one triangle, built by the engine as the game's are: 192 rays, and which of them hit is worked out here, not taken from
// a run. The shader is a small one that looks for its scene as the translated ones do; the game's own shaders are not run here.
// At the end the block is left out once on purpose (xnAlarmPlantForTest: ray_args): the shader finds nothing and the alarm ray_blind says so.
// Needs XN_GPU_LEASE_HELD=1; at most 768 MiB.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <CommonCrypto/CommonDigest.h>
#include "mem.h"
#include "mem_limit.h"
#include "exec.h"
#include "xn_alarm.h"
#include "xn_rt_shaders.h"
#include "shader.h"
#include "exec_native_bind.h"
#include "../../src/gpuc/gpu.h"
#include "../../src/gpuc/backend/dxil_abi.h"

enum { N = sizeof kXnRtOwn / sizeof *kXnRtOwn, PAGES = 64, RAYS = 192 };
extern uint32_t g_xn_ray_own;   // exec_metal.m
static Mem *mem;
static Exec *ex;
static uint64_t io;
static uint32_t fails;
static _Atomic uint32_t faults;
typedef struct { uint64_t out, scene; uint32_t number, table, magic, at; } Ask;
typedef struct { uint32_t version, number; gpuEnv env; uint32_t found, pad; float far[RAYS]; } Out;
_Static_assert(sizeof(Ask) == 32 && sizeof(Out) == 112 + 4 * RAYS && sizeof(gpuEnv) == 96, "layout");
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL line %d: %s: ", __LINE__, #c); printf(__VA_ARGS__); puts(""); } } while (0)

static void on_fault(void *u, const char *name, const char *detail) { (void)u; if (!atomic_fetch_add(&faults, 1)) fprintf(stderr, "engine: %s: %s\n", name ? name : "?", detail ? detail : ""); }
static void on_ended(void *u, uint64_t t, int failed) { (void)u; (void)t; if (failed) atomic_fetch_add(&faults, 1); }
static int limit_idle(uint64_t ns) { return execWaitIdleNoFault(ex, ns) || execIsDead(ex); }
static _Noreturn void stop(const char *what) { fprintf(stderr, "STOP: %s\n", what); if (ex) execDrain(ex); _exit(1); }
static void guest(uint64_t va, void *p, size_t n, int write) {
  uint64_t bad = 0;
  void *h = memHostBegin(mem, va, n, write ? MEM_W : MEM_R, &bad);
  if (!h) stop("guest memory");
  if (write) memcpy(h, p, n); else memcpy(p, h, n);
  memHostEnd(mem, va, n);
}
static void submit(ExecStream *s) {
  memLimitCheck();
  s->version = EXEC_VERSION;
  if (!execSubmit(ex, 0, s)) stop("a submit was refused");
  execDrain(ex);
}
enum { VERTS = 2 * MEM_PAGE, INDICES = VERTS + 256, INSTANCES = 3 * MEM_PAGE, SHAPE = 4 * MEM_PAGE, SCENE = 8 * MEM_PAGE };
static int hit(uint32_t i) { return (float)(i % 16) + 0.5f < 16.0f * (1.0f - ((float)(i / 16) + 0.5f) / 12.0f); }
static void scene(void) {
  float v[9] = {0, 0, 5, 16, 0, 5, 0, 12, 5};
  struct { float row[12]; uint32_t id_mask, at_flags; uint64_t shape; } inst = {{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0}, 0xffu << 24, 0, io + SHAPE};   // D3D12_RAYTRACING_INSTANCE_DESC
  _Static_assert(sizeof inst == 64, "layout");
  uint16_t corner[4] = {0, 1, 2, 0};
  guest(io + VERTS, v, sizeof v, 1);
  guest(io + INDICES, corner, sizeof corner, 1);
  guest(io + INSTANCES, &inst, sizeof inst, 1);
  ExecRtGeom g = {.vertex_va = io + VERTS, .vertex_stride = 12, .vertex_count = 3, .vertex_format = 6, .index_va = io + INDICES, .index_count = 3, .index_format = 57, .geom_flags = EXEC_RT_GEOM_OPAQUE};
  ExecBuildAS b[2] = {{.dst_va = io + SHAPE, .type = EXEC_RT_TYPE_BLAS, .blas_builder = EXEC_RT_BUILDER_BUILD, .geom_count = 1},
                      {.dst_va = io + SCENE, .type = EXEC_RT_TYPE_TLAS, .instances_va = io + INSTANCES, .instance_count = 1}};
  for (uint32_t i = 0; i < 2; i++) {
    ExecOp op = {EXEC_OP_BUILD_AS, i};
    submit(&(ExecStream){.nops = 1, .ops = &op, .nbuild_as = 2, .build_as = b, .nrt_geoms = 1, .rt_geoms = &g});
  }
}
static uint64_t args_lost(void) {   // faults of this one kind
  XnAlarmState a;
  xnAlarmGet(XN_ALARM_RAY_BLIND, &a);
  for (uint32_t i = 0; i < a.nkinds; i++) if (strstr(a.kinds[i].kind, "converter heap")) return a.kinds[i].bad;
  return 0;
}
static Out run(ExecHandle pipe, uint32_t number) {
  static Ask k;
  Out got, none;
  memset(&none, 0xee, sizeof none);
  const uint64_t out = io + MEM_PAGE;
  guest(out, &none, sizeof none, 1);
  k = (Ask){out, io + SCENE, number, 0, 0x72617973u, 0};
  ExecBind b = {.compute = {.user_at = 0, .user_words = 8}, .view_heap = io, .sampler_heap = io};
  ExecDispatch d = {.pipeline = pipe, .bind = 0, .count = {3, 2, 1}};
  ExecOp op = {EXEC_OP_DISPATCH, 0};
  submit(&(ExecStream){.nops = 1, .ops = &op, .ndispatches = 1, .dispatches = &d, .nbinds = 1, .binds = &b, .upload = (const uint8_t *)&k, .upload_bytes = sizeof k});
  guest(out, &got, sizeof got, 0);
  return got;
}
static NSString *sha(const void *p, size_t n) {
  uint8_t h[32];
  CC_SHA256(p, (CC_LONG)n, h);
  NSMutableString *s = [NSMutableString string];
  for (int i = 0; i < 32; i++) [s appendFormat:@"%02x", h[i]];
  return s;
}
// 1: ours ran for this call, with its arguments, and every ray is right. 0: nothing was written, so ours did not run. 2: anything else.
static int ours_ran(ExecHandle pipe, uint32_t number) {
  const Out o = run(pipe, number);
  if (o.version == 0xeeeeeeeeu && o.number == 0xeeeeeeeeu) return 0;
  uint32_t wrong = o.version != 0 || o.number != number || !o.found;
  for (uint32_t i = 0; i < RAYS; i++) wrong += hit(i) ? !(o.far[i] > 4.99f && o.far[i] < 5.01f) : o.far[i] != 0;
  return wrong ? 2 : 1;
}
static void switched(const ExecHandle *both) {
  uint32_t on = 0, off = 0, others = 0, number = 400;
  g_xn_ray_own = 0;   // the start value may keep some of ours
  for (uint32_t i = 0; i < N; i++) off += ours_ran(both[i], number++) == 0;      // the pack's fits and runs; without a pack this same call runs ours
  CHECK(off == N, "before any switch the pack's version ran for %u of %u", off, (uint32_t)N);
  off = 0;
  for (uint32_t bit = 0; bit < N; bit++) {
    __atomic_store_n(&g_xn_ray_own, 1u << bit, __ATOMIC_RELAXED);
    for (uint32_t i = 0; i < N; i++) {
      const int k = ours_ran(both[i], number++);
      if (i == bit) on += k == 1; else others += k != 0;
    }
    __atomic_store_n(&g_xn_ray_own, 0u, __ATOMIC_RELAXED);
    off += ours_ran(both[bit], number++) == 0;
  }
  printf("switch: ours ran right for %u of %u bits, %u other shaders changed with them, the pack's was back for %u\n", on, (uint32_t)N, others, off);
  CHECK(on == N, "ours ran right for %u bits", on); CHECK(!others, "%u others changed", others); CHECK(off == N, "the pack's was back for %u", off);
  CHECK(!args_lost(), "the alarm fired %llu times", (unsigned long long)args_lost());
  // Planted: the argument block is not given back. The same look must then not say that ours ran right.
  xnAlarmPlantForTest("ray_args", 0);
  __atomic_store_n(&g_xn_ray_own, 1u, __ATOMIC_RELAXED);
  const int lost = ours_ran(both[0], number++), after = ours_ran(both[0], number++);
  __atomic_store_n(&g_xn_ray_own, 0u, __ATOMIC_RELAXED);
  xnAlarmPlantForTest(NULL, 0);
  CHECK(lost != 1 && args_lost() == 1, "planted: the look says %d, the alarm %llu", lost, (unsigned long long)args_lost());
  CHECK(after == 1, "after the planted fault: %d", after);
}

// A file of a cache's stages folder (StageCacheHdr, gfx_pso.c).
typedef struct { uint32_t magic, ver, reflect_sz, ir_len, nbind_slots, abi_bytes; uint64_t plan; ShaderReflect reflect; } StageFile;
static ExecPipelineDesc stage_file(NSString *path, uint8_t key) {
  NSData *f = [NSData dataWithContentsOfFile:path];
  const StageFile *h = f.bytes;
  if (f.length < sizeof *h || h->magic != 0x31534E58u || h->ver != 8u || h->reflect_sz != sizeof(ShaderReflect) || h->abi_bytes != sizeof(DxilAbi) ||
      f.length != sizeof *h + h->ir_len + h->nbind_slots * sizeof(ExecBindSlot) + h->abi_bytes) stop("not a stage file with an interface");
  uint8_t *at = malloc(f.length), *slots = malloc(h->nbind_slots * sizeof(ExecBindSlot) + 1), *abi = malloc(sizeof(DxilAbi));
  memcpy(at, h + 1, h->ir_len); memcpy(slots, (const uint8_t *)(h + 1) + h->ir_len, h->nbind_slots * sizeof(ExecBindSlot));
  memcpy(abi, (const uint8_t *)(h + 1) + h->ir_len + h->nbind_slots * sizeof(ExecBindSlot), sizeof(DxilAbi));
  ExecPipelineDesc p = {.compute_lib = at, .compute_bytes = h->ir_len, .guest_hash = {0, 0, XN_RT_SCREEN_PROBES}, .stage_stores = XN_STAGE_STORES_KNOWN | XN_STAGE_STORES_MEM,
                        .bind_slots = (const ExecBindSlot *)slots, .nbind_slots = h->nbind_slots, .bind_plan_hash = h->plan, .msc_abi = abi, .msc_abi_bytes = sizeof(DxilAbi)};
  memcpy(p.group, h->reflect.group, 12); memcpy(p.guest_group, h->reflect.guest_group, 12);
  p.key[0] = key;
  return p;
}
static int chosen(ExecHandle pipe) {   // 2 the pack's version, 1 ours, 3 the converter's, 0 the engine said nothing new
  static uint8_t root[256];
  enum { ARGS = 40 * MEM_PAGE };
  uint32_t none[3] = {0, 0, 0};
  guest(io + ARGS, none, sizeof none, 1);
  char path[] = XN_TEST_TMP "/xn_ray_row.XXXXXX", line[1024];
  const int fd = mkstemp(path), old = dup(2);
  if (fd < 0) stop("no temporary file");
  unlink(path); fflush(stderr); dup2(fd, 2);
  ExecBind b = {.compute = {.user_at = 0, .user_words = 64}, .view_heap = io, .sampler_heap = io};
  ExecDispatch d = {.pipeline = pipe, .flags = EXEC_DRAW_INDIRECT, .bind = 0, .args_va = io + ARGS, .args_stride = 12, .args_max = 1};
  ExecOp op = {EXEC_OP_DISPATCH, 0};
  submit(&(ExecStream){.nops = 1, .ops = &op, .ndispatches = 1, .dispatches = &d, .nbinds = 1, .binds = &b, .upload = root, .upload_bytes = sizeof root});
  fflush(stderr); dup2(old, 2); close(old);
  int k = 0;
  FILE *f = fdopen(fd, "r");
  rewind(f);
  while (fgets(line, sizeof line, f)) {
    if (!strncmp(line, "[RT_SHADER] a403e76e now runs ", 30)) { k = strstr(line, "the pack's version") ? 2 : strstr(line, "our text") ? 1 : 3; }
    fputs(line, stdout);
  }
  fclose(f);
  return k;
}
static void row(NSString *st, ExecHandle ours) {
  char why[160] = "";
  ExecPipelineDesc p = stage_file(st, 90), c = stage_file([st stringByAppendingString:@".classes"], 91);
  p.fallback_pipeline = ours;
  const ExecHandle bare = execPipeline(ex, &p, why);
  if (!bare) stop(why);
  ExecNbProofPair empty = {0};
  g_xn_ray_own = 0;
  const int without = chosen(bare);
  // Such a version is only taken from the archive, never compiled for the game. Missing there it is left out, although the pack's part of it fits.
  c.nb_is_specialized = 1; c.fallback_pipeline = 0;
  CHECK(!execPipeline(ex, &c, why) && strstr(why, "archive miss"), "not in the archive, but made: %s", why);
  c.nb_is_specialized = 0;
  if (!execPipeline(ex, &c, why)) stop(why);   // what a precompile does
  c.nb_is_specialized = 1; c.key[0]++;
  const ExecHandle fixed = execPipeline(ex, &c, why);
  if (!fixed) stop(why);
  execInstallSpecializedPipe(ex, bare, fixed, &empty);
  const int with = chosen(bare);
  g_xn_ray_own = 64;
  const int bit = chosen(bare);
  g_xn_ray_own = 0;
  const int back = chosen(bare);
  printf("row: 2 the pack's version, 1 ours, 3 the converter's: without the fixed formats %d, with them %d, RAY_OWN set %d, cleared %d\n", without, with, bit, back);
  CHECK(without == 1, "without the version with fixed formats: %d", without); CHECK(with == 2, "with it: %d", with);
  CHECK(bit == 1, "RAY_OWN: %d", bit); CHECK(back == 2, "RAY_OWN cleared: %d", back);
}

int main(int argc, char **argv) { @autoreleasepool {
  const int real = argc == 4 && !strcmp(argv[1], "--row");
  const int sw = argc > 1 && !strcmp(argv[1], "--switch");
  setvbuf(stdout, NULL, _IOLBF, 0);
  if (!getenv("XN_GPU_LEASE_HELD")) { fprintf(stderr, "run it under the GPU lock\n"); return 2; }
  setenv("XNATIVE_HW_RT", "only", 1);
  id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
  memLimitStart(dev, 768);
  NSData *lib[2];
  for (int i = 0; i < 2; i++)
    if (!(lib[i] = [NSData dataWithContentsOfFile:[[@(argv[0]) stringByDeletingLastPathComponent] stringByAppendingFormat:@"/ray_fallback%d.metallib", i]])) stop("a metallib is missing beside the program");
  MemErr me = MEM_OK;
  static uint32_t pages[PAGES], gone[PAGES];
  if (!(mem = memCreateWithResidency((__bridge void *)dev, &me, 0))) return MEM_LIMIT_BROKEN;
  memSetGpuFallback(mem, 1);
  if (memReserve(mem, 0, (uint64_t)PAGES * MEM_PAGE, MEM_PAGE, MEM_LO, MEM_HI, &io) != MEM_OK || memPages(mem, PAGES, 1, pages) != MEM_OK) return MEM_LIMIT_BROKEN;
  for (uint32_t i = 0; i < PAGES; i++) { pages[i] = pages[0] + i; gone[i] = MEM_NONE; }
  if (memMap(mem, io, pages, PAGES, MEM_W) != MEM_OK) return MEM_LIMIT_BROKEN;
  ExecConfig ec = {.flags = EXEC_CHECK_FATAL, .queues = 2, .view_rows = 256, .sampler_rows = 16, .ended = on_ended, .fault = on_fault};
  static DxilAbi abi;
  abi.user_cb_slot = UINT32_MAX; abi.gx = 32; abi.gy = abi.gz = 1;
  NSString *pack = [[@(argv[0]) stringByDeletingLastPathComponent] stringByAppendingFormat:@"/test_ray_fallback.%d", (int)getpid()];
  if (sw) {
    [NSFileManager.defaultManager createDirectoryAtPath:pack withIntermediateDirectories:YES attributes:nil error:nil];
    NSMutableArray *rows = [NSMutableArray array];
    for (uint32_t i = 0; i < N; i++) {
      NSString *h = [NSString stringWithFormat:@"%016llx", (unsigned long long)kXnRtOwn[i]];
      [lib[1] writeToFile:[NSString stringWithFormat:@"%@/%@.metallib", pack, h] atomically:NO];
      [rows addObject:@{@"guest_hash": h, @"stage": @"cs", @"route": @"msc", @"stock_sha256": sha(lib[1].bytes, lib[1].length), @"abi_sha256": sha(&abi, sizeof abi),
                        @"entry": @"main0", @"sha256": sha(lib[1].bytes, lib[1].length), @"group": @[@32, @1, @1], @"indirect": @NO}];
    }
    [[NSJSONSerialization dataWithJSONObject:rows options:0 error:nil] writeToFile:[pack stringByAppendingString:@"/pack.json"] atomically:NO];
    ec.shader_pack_dir = pack.UTF8String;
  }
  if (real) ec.shader_pack_dir = argv[2];
  ExecErr ee = EXEC_OK;
  if (!(ex = execCreate((__bridge void *)dev, mem, &ec, &ee))) return MEM_LIMIT_BROKEN;
  mem_limit_idle = limit_idle;
  ExecOp op = {EXEC_OP_MAP, 0};
  ExecMap mp = {.va = io, .pages = PAGES};
  submit(&(ExecStream){.nops = 1, .ops = &op, .nmaps = 1, .maps = &mp, .npage_list = PAGES, .page_list = pages});

  char why[160] = "";
  ExecPipelineDesc own = {.compute_lib = lib[0].bytes, .compute_bytes = lib[0].length, .group = {32, 1, 1}, .guest_group = {32, 1, 1}, .guest_hash = {0, 0, XN_RT_LEAKPLUG_TRACE},
                          .stage_stores = XN_STAGE_STORES_KNOWN | XN_STAGE_STORES_MEM};
  own.key[0] = 1;
  const ExecHandle direct = execPipeline(ex, &own, why);
  if (!direct) stop(why);
  scene();
  if (real) row(@(argv[3]), direct);
  ExecHandle last = 0, made[N];
  uint32_t ran = 0, same = 0, want = 0, hits[2] = {0, 0}, wrong[2] = {0, 0};
  for (uint32_t i = 0; i < RAYS; i++) want += (uint32_t)hit(i);
  for (uint32_t i = 0; i < N && !real; i++) {
    ExecPipelineDesc p = own;
    p.compute_lib = lib[1].bytes; p.compute_bytes = lib[1].length;
    p.guest_hash[2] = kXnRtOwn[i]; p.key[0] = (uint8_t)(i + 2);
    p.msc_abi = &abi; p.msc_abi_bytes = sizeof abi;
    p.fallback_pipeline = direct;
    const ExecHandle both = execPipeline(ex, &p, why);   // without --switch no shader pack is loaded: its version fits no dispatch
    if (!both) stop(why);
    last = made[i] = both;
    if (sw) continue;
    const Out a = run(direct, 100 + i), b = run(both, 200 + i);
    CHECK(a.version == 0 && a.number == 100 + i, "%016llx: the direct call wrote nothing", (unsigned long long)kXnRtOwn[i]);
    CHECK(a.env.window && a.env.views && a.env.reserved, "%016llx: the direct call has no scenes to look in", (unsigned long long)kXnRtOwn[i]);
    CHECK(b.version == 0 && b.number == 200 + i, "%016llx: the fallback did not find its arguments", (unsigned long long)kXnRtOwn[i]);
    ran += b.version == 0 && b.number == 200 + i;
    for (uint32_t i2 = 0; i2 < RAYS; i2++)
      for (int w = 0; w < 2; w++) {
        const float far = (w ? &b : &a)->far[i2];
        hits[w] += far > 4.99f && far < 5.01f;
        wrong[w] += hit(i2) ? !(far > 4.99f && far < 5.01f) : far != 0;
      }
    gpuEnv x = a.env, y = b.env;
    x.user = y.user = 0;        // a new place for each dispatch
    x.tag = y.tag = 0;          // names the dispatch
    const int eq = !memcmp(&x, &y, sizeof x);
    CHECK(eq, "%016llx: the fallback read another block than the direct call", (unsigned long long)kXnRtOwn[i]);
    same += eq;
  }
  if (sw) switched(made);
  else if (!real) {
  printf("fallback: %u of %u shaders ran with their arguments, %u read the same block as the direct call\n", ran, (uint32_t)N, same);
  printf("rays that hit, of %u each time: %u expected, direct call %u, fallback %u; wrong rays %u and %u\n", RAYS * (uint32_t)N, want * (uint32_t)N, hits[0], hits[1], wrong[0], wrong[1]);
  CHECK(!wrong[0], "the direct call"); CHECK(!wrong[1], "the fallback");
  CHECK(!args_lost(), "the alarm fired %llu times for good dispatches", (unsigned long long)args_lost());
  xnAlarmPlantForTest("ray_args", 0);
  const Out lost = run(last, 300), after = run(last, 301);
  xnAlarmPlantForTest(NULL, 0);
  CHECK(lost.number != 300, "the planted fault did not happen");
  CHECK(args_lost() == 1, "one planted fault, the alarm counted %llu", (unsigned long long)args_lost());
  CHECK(after.number == 301 && after.found, "the dispatch after the planted fault");
  printf("planted fault: happened %d, alarm %llu\n", lost.number != 300, (unsigned long long)args_lost());
  }
  CHECK(!atomic_load(&faults), "the engine reported %u faults", atomic_load(&faults));
  submit(&(ExecStream){.nops = 1, .ops = &op, .nmaps = 1, .maps = &mp, .npage_list = PAGES, .page_list = gone});
  mem_limit_idle = NULL;
  execDestroy(ex); ex = NULL;
  memRelease(mem, io, (uint64_t)PAGES * MEM_PAGE);
  memFree(mem, pages[0], PAGES);
  memDestroy(mem);
  if (sw) [NSFileManager.defaultManager removeItemAtPath:pack error:nil];
  printf("test_ray_fallback%s: %s\n", sw ? " --switch" : real ? " --row" : "", fails ? "FAIL" : "PASS");
  return memLimitRc(fails ? 1 : 0);
} }
