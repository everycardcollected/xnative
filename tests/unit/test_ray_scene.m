// The alarm ray_blind notices every ray shader that starts without a usable scene (exec_rt_scene_log.h), in the engine
// itself. Each fault is really made (xnAlarmPlantForTest): the GPU's rays show that it happened, and the alarm must name it, once, and
// nothing else. Before, between and after the faults the same dispatch must count none.
//
// test_ray_scene 0 = every planted fault found under its own name, 0 for the good dispatches, and the summary says the same
//
// The scene is one triangle at distance 5 or 7, built by the engine as the game's are; the shader is the one of test_ray_fallback.m.
// Needs XN_GPU_LEASE_HELD=1; at most 768 MiB.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include "mem.h"
#include "mem_limit.h"
#include "exec.h"
#include "xn_alarm.h"
#include "exec_rt_scene_log.h"
#include "xn_rt_scene_slots.h"
#include "../../src/gpuc/gpu.h"

enum { PAGES = 64, RAYS = 192 };
static Mem *mem;
static Exec *ex;
static uint64_t io;
static uint32_t fails;
static _Atomic uint32_t faults;
static ExecHandle pipe_;
typedef struct { uint64_t out, scene; uint32_t number, table, magic, at; } Ask;   // table is root word 5, as in the game's ray shaders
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
enum { VERTS = 2 * MEM_PAGE, INDICES = VERTS + 256, INSTANCES = 3 * MEM_PAGE, SHAPE = 4 * MEM_PAGE, SCENE = 8 * MEM_PAGE,
       OTHER = 5 * MEM_PAGE, TABLE = 6 * MEM_PAGE, LISTS = 7 * MEM_PAGE, SCENES = 16 * MEM_PAGE, MANY = 12 };   // the second part: MANY scenes, a page each
static int hit(uint32_t i) { return (float)(i % 16) + 0.5f < 16.0f * (1.0f - ((float)(i / 16) + 0.5f) / 12.0f); }
static void build_as(uint32_t which) {   // 0 the triangle, 1 the scene
  ExecRtGeom g = {.vertex_va = io + VERTS, .vertex_stride = 12, .vertex_count = 3, .vertex_format = 6, .index_va = io + INDICES, .index_count = 3, .index_format = 57, .geom_flags = EXEC_RT_GEOM_OPAQUE};
  ExecBuildAS b[2] = {{.dst_va = io + SHAPE, .type = EXEC_RT_TYPE_BLAS, .blas_builder = EXEC_RT_BUILDER_BUILD, .geom_count = 1},
                      {.dst_va = io + SCENE, .type = EXEC_RT_TYPE_TLAS, .instances_va = io + INSTANCES, .instance_count = 1}};
  ExecOp op = {EXEC_OP_BUILD_AS, which};
  submit(&(ExecStream){.nops = 1, .ops = &op, .nbuild_as = 2, .build_as = b, .nrt_geoms = 1, .rt_geoms = &g});
}
static void shape(void) {
  float v[9] = {0, 0, 5, 16, 0, 5, 0, 12, 5};
  uint16_t corner[4] = {0, 1, 2, 0};
  guest(io + VERTS, v, sizeof v, 1);
  guest(io + INDICES, corner, sizeof corner, 1);
  build_as(0);
}
static void scene(float away) {   // the triangle at distance 5 + away
  struct { float row[12]; uint32_t id_mask, at_flags; uint64_t shape; } inst = {{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, away}, 0xffu << 24, 0, io + SHAPE};   // D3D12_RAYTRACING_INSTANCE_DESC
  _Static_assert(sizeof inst == 64, "layout");
  guest(io + INSTANCES, &inst, sizeof inst, 1);
  build_as(1);
}
typedef struct { float row[12]; uint32_t id_mask, at_flags; uint64_t shape; } Instance;   // D3D12_RAYTRACING_INSTANCE_DESC
static uint32_t number, wanted[RSL_CASES], started;
static uint64_t scene_at(uint32_t i) { return io + SCENES + (uint64_t)i * MEM_PAGE; }
static float far_of(uint32_t i) { return 5 + (float)i; }
static void build_one(uint32_t i) {   // scene i: the triangle at distance far_of(i)
  Instance inst = {{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, (float)i}, 0xffu << 24, 0, io + SHAPE};
  guest(io + LISTS + i * 256ull, &inst, sizeof inst, 1);
  ExecBuildAS b = {.dst_va = scene_at(i), .type = EXEC_RT_TYPE_TLAS, .instances_va = io + LISTS + i * 256ull, .instance_count = 1};
  ExecOp op = {EXEC_OP_BUILD_AS, 0};
  submit(&(ExecStream){.nops = 1, .ops = &op, .nbuild_as = 1, .build_as = &b});
}
// The scene that stands in the table at byte `at`, as gfx_desc.c writes it.
static void name_scene(uint32_t at, uint64_t va) { uint32_t w[8] = {(uint32_t)va, (uint32_t)(va >> 32) & 0xffffu, va ? ~0u : 0u, 0}; guest(io + TABLE + at, w, sizeof w, 1); }
// One dispatch. far: the distance at which the rays must hit, 0: none hits.
static uint32_t table_at = ~0u;   // the shader takes the scene from the table at this byte; ~0: from its root words
static ExecBuildAS first[2];       // built in the same submission, just before the dispatch
static ExecRtGeom geom;
static uint32_t nfirst;
static void run(float far, int line) {
  static Ask k;
  Out got, none;
  memset(&none, 0xee, sizeof none);
  const uint64_t out = io + MEM_PAGE;
  guest(out, &none, sizeof none, 1);
  k = (Ask){out, io + SCENE, ++number, 0, 0x72617973u, 0};
  if (table_at != ~0u) { k.scene = io & ~0xffffffffull; k.table = (uint32_t)(io + TABLE); k.at = table_at; }
  ExecBind b = {.compute = {.user_at = 0, .user_words = 8}, .view_heap = io, .sampler_heap = io, .nviews = table_at != ~0u ? PAGES * (uint32_t)(MEM_PAGE / 32) : 0};
  ExecDispatch d = {.pipeline = pipe_, .bind = 0, .count = {3, 2, 1}};
  ExecOp op[3] = {{EXEC_OP_BUILD_AS, 0}, {EXEC_OP_BUILD_AS, 1}, {EXEC_OP_DISPATCH, 0}};
  submit(&(ExecStream){.nops = 1 + nfirst, .ops = &op[2 - nfirst], .nbuild_as = nfirst, .build_as = nfirst ? first : NULL, .nrt_geoms = nfirst ? 1 : 0, .rt_geoms = nfirst ? &geom : NULL, .ndispatches = 1, .dispatches = &d, .nbinds = 1, .binds = &b, .upload = (const uint8_t *)&k, .upload_bytes = sizeof k});
  guest(out, &got, sizeof got, 0);
  started++;
  CHECK(got.number == number, "line %d: the shader did not run", line);
  uint32_t wrong = 0;
  for (uint32_t i = 0; i < RAYS; i++) { const float w = far > 0 && hit(i) ? far : 0; wrong += !(got.far[i] > w - 0.01f && got.far[i] < w + 0.01f); }
  CHECK(!wrong, "line %d: %u of %u rays are not as they must be", line, wrong, RAYS);
}
static void alarms(int line) {   // exactly the ones in wanted
  XnAlarmState a;
  xnAlarmGet(XN_ALARM_RAY_BLIND, &a);
  uint64_t all = 0;
  for (uint32_t c = 0; c < RSL_FAULTS; c++) {
    uint64_t n = 0;
    for (uint32_t i = 0; i < a.nkinds; i++) if (!strcmp(a.kinds[i].kind, kRslName[c])) n = a.kinds[i].bad;
    CHECK(n == wanted[c], "line %d: %s: %llu, must be %u", line, kRslName[c], (unsigned long long)n, wanted[c]);
    all += wanted[c];
  }
  CHECK(a.bad == all && a.of == started, "line %d: the alarm says %llu of %llu, must be %llu of %u", line, (unsigned long long)a.bad, (unsigned long long)a.of, (unsigned long long)all, started);
}
static FILE *said;   // what the engine printed
static int was = -1;
static void listen(void) { fflush(stderr); said = tmpfile(); was = dup(2); dup2(fileno(said), 2); }
static void hear(void) { fflush(stderr); dup2(was, 2); close(was); }
static uint32_t lines(const char *a, const char *b, const char *c) {
  char row[2048];
  uint32_t n = 0;
  rewind(said);
  while (fgets(row, sizeof row, said)) n += strstr(row, a) && strstr(row, b) && strstr(row, c);
  return n;
}
#define RUN(far) run(far, __LINE__)
#define ALARMS() alarms(__LINE__)

int main(int argc, char **argv) { @autoreleasepool {
  (void)argc;
  setvbuf(stdout, NULL, _IOLBF, 0);
  if (!getenv("XN_GPU_LEASE_HELD")) { fprintf(stderr, "run it under the GPU lock\n"); return 2; }
  setenv("XNATIVE_HW_RT", "only", 1);
  id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
  memLimitStart(dev, 768);
  NSData *lib = [NSData dataWithContentsOfFile:[[@(argv[0]) stringByDeletingLastPathComponent] stringByAppendingString:@"/ray_fallback0.metallib"]];
  if (!lib) stop("the metallib is missing beside the program");
  MemErr me = MEM_OK;
  static uint32_t pages[PAGES], gone[PAGES];
  if (!(mem = memCreateWithResidency((__bridge void *)dev, &me, 0))) return MEM_LIMIT_BROKEN;
  memSetGpuFallback(mem, 1);
  if (memReserve(mem, 0, (uint64_t)PAGES * MEM_PAGE, MEM_PAGE, MEM_LO, MEM_HI, &io) != MEM_OK || memPages(mem, PAGES, 1, pages) != MEM_OK) return MEM_LIMIT_BROKEN;
  for (uint32_t i = 0; i < PAGES; i++) { pages[i] = pages[0] + i; gone[i] = MEM_NONE; }
  if (memMap(mem, io, pages, PAGES, MEM_W) != MEM_OK) return MEM_LIMIT_BROKEN;
  ExecConfig ec = {.flags = EXEC_CHECK_FATAL, .queues = 2, .view_rows = 256, .sampler_rows = 16, .ended = on_ended, .fault = on_fault};
  ExecErr ee = EXEC_OK;
  if (!(ex = execCreate((__bridge void *)dev, mem, &ec, &ee))) return MEM_LIMIT_BROKEN;
  mem_limit_idle = limit_idle;
  ExecOp op = {EXEC_OP_MAP, 0};
  ExecMap mp = {.va = io, .pages = PAGES};
  submit(&(ExecStream){.nops = 1, .ops = &op, .nmaps = 1, .maps = &mp, .npage_list = PAGES, .page_list = pages});

  char why[160] = "";
  ExecPipelineDesc own = {.compute_lib = lib.bytes, .compute_bytes = lib.length, .group = {32, 1, 1}, .guest_group = {32, 1, 1}, .guest_hash = {0, 0, XN_RT_LEAKPLUG_TRACE},
                          .stage_stores = XN_STAGE_STORES_KNOWN | XN_STAGE_STORES_MEM};
  own.key[0] = 1;
  if (!(pipe_ = execPipeline(ex, &own, why))) stop(why);

  RUN(0); wanted[RSL_NONE_BUILT]++; ALARMS();   // no plant: nothing is built yet
  shape();
  for (int i = 0; i < 8; i++) { scene(i & 1 ? 2 : 0); RUN(i & 1 ? 7 : 5); RUN(i & 1 ? 7 : 5); }
  ALARMS();
  static const struct { const char *plant; int c; float far; } kFault[] = {
    {"ray_table", RSL_NO_TABLE, 0}, {"ray_empty", RSL_ALL_EMPTY, 0}, {"ray_mesh", RSL_NO_MESH, 0}, {"ray_old", RSL_OLD, 5}, {"ray_slot", RSL_NO_SLOT, 0}, {"ray_scene", RSL_OFF, 0}};
  for (uint32_t i = 0; i < sizeof kFault / sizeof *kFault; i++) {
    scene(0); RUN(5); ALARMS();
    xnAlarmPlantForTest(kFault[i].plant, 0);
    scene(2);   // asked for at distance 7
    RUN(kFault[i].far);
    xnAlarmPlantForTest(NULL, 0);
    wanted[kFault[i].c]++;
    scene(2);   // a good build; it also brings the GPU's verdict on the one before
    RUN(7); ALARMS();
    printf("%s: %s\n", kFault[i].plant, fails ? "see above" : "happened, found once under its name, and nothing else");
  }
  for (int i = 0; i < 8; i++) { scene(0); RUN(5); }
  ALARMS();
  // Many scenes in one frame. The first one built is off: a shader that is given it must say so, one that is given another must not.
  char va0[32], va1[32];
  snprintf(va0, sizeof va0, "scene %llx", (unsigned long long)scene_at(0)); snprintf(va1, sizeof va1, "scene %llx", (unsigned long long)scene_at(1));
  static const uint32_t kMany[] = {5, 8, MANY};
  name_scene(0x20, scene_at(0)); name_scene(0x80, scene_at(1));
  listen();
  for (uint32_t m = 0; m < 3; m++) {
    for (uint32_t i = 0; i < kMany[m]; i++) build_one(i);
    table_at = 0x20; RUN(far_of(0)); table_at = 0x80; RUN(far_of(1)); ALARMS();
    for (uint32_t i = 0; i < kMany[m]; i++) {
      xnAlarmPlantForTest(i ? NULL : "ray_scene", 0);
      build_one(i);
    }
    // The table names both, so both could be traced, and the alarm speaks for either.
    table_at = 0x20; RUN(0); wanted[RSL_OFF]++; ALARMS();
    name_scene(0x20, 0);   // now only the second one, which is good
    table_at = 0x80; RUN(far_of(1)); ALARMS();
    name_scene(0x20, scene_at(0));
    build_one(0);
    table_at = 0x20; RUN(far_of(0)); ALARMS();
  }
  hear();
  // The shader's own list: it loads +a0 and not +c0. A scene that is off is a fault in one and silent in the other, and nothing else changes.
  CHECK(kXnRtSceneSlots[xnRtShaderIndex(XN_RT_LEAKPLUG_TRACE) - 1u].load[1] >> 5 & 1u && !(kXnRtSceneSlots[xnRtShaderIndex(XN_RT_LEAKPLUG_TRACE) - 1u].load[1] >> 6 & 1u), "the places of the test");
  CHECK(lines("[RAY_LOST]", va0, "planted") == 3 && lines("[RAY_LOST]", va1, "") == 0, "the first of many: %u and %u", lines("[RAY_LOST]", va0, "planted"), lines("[RAY_LOST]", va1, ""));
  CHECK(lines("[RAY_GIVEN]", "+20 names", va0) == 1 && lines("[RAY_GIVEN]", "+80 names", va1) == 1 && lines("[RAY_GIVEN]", "+20 names", va1) == 0, "the places of the scenes");
  fclose(said);
  name_scene(0x20, 0); xnAlarmPlantForTest("ray_scene", 0); build_one(0); xnAlarmPlantForTest(NULL, 0); build_one(1);
  name_scene(0xc0, scene_at(0));
  listen(); table_at = 0x80; RUN(far_of(1)); ALARMS(); hear();
  CHECK(lines("[RAY_GIVEN]", "+c0 names", "not loaded by the shader") == 1, "a scene in a place that is not loaded");
  fclose(said);
  name_scene(0xc0, 0); name_scene(0xa0, scene_at(0));
  table_at = 0x80; RUN(far_of(1)); wanted[RSL_OFF]++; ALARMS();
  name_scene(0xa0, 0); build_one(0);
  // The two places are swapped. The rays show which scene the shader traces, and the log must name the same one.
  listen();
  name_scene(0x20, scene_at(1)); name_scene(0x80, scene_at(0));
  table_at = 0x20; RUN(far_of(1)); table_at = 0x80; RUN(far_of(0)); ALARMS();
  hear();
  CHECK(lines("[RAY_GIVEN]", "+20 names", va1) == 1 && lines("[RAY_GIVEN]", "+80 names", va0) == 1, "the swap was not noticed");
  fclose(said);
  printf("many scenes, and the two places swapped: %s\n", fails ? "see above" : "the log names the scene that the rays hit");
  // Another object is made anew after the scene, in the same submission: larger, so in new memory. Is it in the scene?
  uint16_t *many = calloc(3000, 2);
  for (int i = 0; i < 3000; i++) many[i] = (uint16_t)(i < 3 ? i : 0);
  const char *hold_env = getenv("XNATIVE_RT_SCENE_HOLD");
  const int hold = !hold_env || !*hold_env || atoi(hold_env) > 0;   // the default: the object that was there is kept, and the scene stays on. 0: it goes dark
  for (int in = 0; in < 2; in++) {
    const uint64_t shape_va = io + (in ? SHAPE : OTHER);
    guest(io + VERTS + 256, many, 6000, 1);
    geom = (ExecRtGeom){.vertex_va = io + VERTS, .vertex_stride = 12, .vertex_count = 3, .vertex_format = 6, .index_va = io + VERTS + 256, .index_count = 3, .index_format = 57, .geom_flags = EXEC_RT_GEOM_OPAQUE};
    ExecBuildAS small = {.dst_va = shape_va, .type = EXEC_RT_TYPE_BLAS, .blas_builder = EXEC_RT_BUILDER_BUILD, .geom_count = 1};
    ExecOp op = {EXEC_OP_BUILD_AS, 0};
    submit(&(ExecStream){.nops = 1, .ops = &op, .nbuild_as = 1, .build_as = &small, .nrt_geoms = 1, .rt_geoms = &geom});
    build_one(0); build_one(1);
    geom.index_count = 3000;
    first[0] = (ExecBuildAS){.dst_va = scene_at(1), .type = EXEC_RT_TYPE_TLAS, .instances_va = io + LISTS + 256, .instance_count = 1};
    first[1] = small;
    nfirst = 2; table_at = 0x20;
    listen();
    RUN(hold ? far_of(1) : 0);   // without the switch: off, although only the second case touches it
    hear();
    wanted[RSL_OFF] += !hold; nfirst = 0; ALARMS();
    if (hold) CHECK(lines("[RAY_LOST]", va1, "") == 0, "a kept scene is told as lost");
    else CHECK(lines("[RAY_LOST]", va1, in ? "1 in the scene, 0 not in it, 0 not known" : "0 in the scene, 1 not in it, 0 not known") == 1 && lines("[RAY_LOST]", va1, "object rebuilt in new memory") == 1, "object %s the scene",
          in ? "in" : "not in");
    rewind(said);
    for (char row[600]; fgets(row, sizeof row, said);) if (strstr(row, "[RAY_LOST]")) fputs(row, stdout);
    fclose(said);
    build_one(0); build_one(1); RUN(far_of(1)); ALARMS();
  }
  free(many);
  const uint32_t offs = wanted[RSL_OFF];
  CHECK(!atomic_load(&faults), "the engine reported %u faults", atomic_load(&faults));
  submit(&(ExecStream){.nops = 1, .ops = &op, .nmaps = 1, .maps = &mp, .npage_list = PAGES, .page_list = gone});
  mem_limit_idle = NULL;
  // the summary at the end of a run
  fflush(stderr);
  FILE *f = tmpfile();
  const int was = dup(2);
  dup2(fileno(f), 2);
  execDestroy(ex); ex = NULL;
  fflush(stderr); dup2(was, 2); close(was);
  rewind(f);
  char row[2048], want[256], many_off[64];
  int told = 0, cases = 0;
  snprintf(want, sizeof want, "dispatches=%u indirect=0 faults=%u | not checked: meshes 0 of", started, 6 + offs);
  snprintf(many_off, sizeof many_off, "switched off: %u, frames", offs);
  while (fgets(row, sizeof row, f)) if (strstr(row, "[RAY_SCENE]")) {
    fputs(row, stdout);
    told += strstr(row, want) != NULL;
    for (uint32_t c = 0; c < RSL_FAULTS; c++) cases += wanted[c] && strstr(row, kRslName[c]) && strstr(row, c == RSL_OFF ? many_off : ": 1, frames");
  }
  fclose(f);
  CHECK(told == 1 && cases == 7, "the summary: %d and %d", told, cases);
  memRelease(mem, io, (uint64_t)PAGES * MEM_PAGE);
  memFree(mem, pages[0], PAGES);
  memDestroy(mem);
  puts(fails ? "test_ray_scene: FAIL" : "test_ray_scene: PASS");
  return memLimitRc(fails ? 1 : 0);
} }
