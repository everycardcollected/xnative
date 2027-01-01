// The ray fallback must restore the argument block after the converter has replaced it.
// The scene is one triangle, built by the engine as the game's are: 192 rays, and which of them hit is worked out here, not taken from
// a run. The shader is a small one that looks for its scene as the translated ones do; the game's own shaders are not run here.
// At the end the block is left out once on purpose (xnAlarmPlantForTest: ray_args): the shader finds nothing and the alarm ray_blind says so.
// Needs XN_GPU_LEASE_HELD=1; at most 768 MiB.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include "mem.h"
#include "mem_limit.h"
#include "exec.h"
#include "xn_alarm.h"
#include "xn_rt_shaders.h"
#include "../../src/gpuc/gpu.h"
#include "../../src/gpuc/backend/dxil_abi.h"

enum { N = sizeof kXnRtOwn / sizeof *kXnRtOwn, PAGES = 64, RAYS = 192 };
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
int main(int argc, char **argv) { @autoreleasepool {
  if (argc != 1) return 2;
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
  ExecHandle last = 0;
  uint32_t ran = 0, same = 0, want = 0, hits[2] = {0, 0}, wrong[2] = {0, 0};
  for (uint32_t i = 0; i < RAYS; i++) want += (uint32_t)hit(i);
  for (uint32_t i = 0; i < N; i++) {
    ExecPipelineDesc p = own;
    p.compute_lib = lib[1].bytes; p.compute_bytes = lib[1].length;
    p.guest_hash[2] = kXnRtOwn[i]; p.key[0] = (uint8_t)(i + 2);
    p.msc_abi = &abi; p.msc_abi_bytes = sizeof abi;
    p.fallback_pipeline = direct;
    const ExecHandle both = execPipeline(ex, &p, why);
    if (!both) stop(why);
    last = both;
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
  CHECK(!atomic_load(&faults), "the engine reported %u faults", atomic_load(&faults));
  submit(&(ExecStream){.nops = 1, .ops = &op, .nmaps = 1, .maps = &mp, .npage_list = PAGES, .page_list = gone});
  mem_limit_idle = NULL;
  execDestroy(ex); ex = NULL;
  memRelease(mem, io, (uint64_t)PAGES * MEM_PAGE);
  memFree(mem, pages[0], PAGES);
  memDestroy(mem);
  printf("test_ray_fallback: %s\n", fails ? "FAIL" : "PASS");
  return memLimitRc(fails ? 1 : 0);
} }
