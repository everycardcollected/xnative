// test_rt_spots_gpu.m: RT_PLACES in the engine, with real rays. A scene of 1,500 objects over 120 frames: the camera drives, 90 objects move by
// themselves, 3 go and 3 come in every frame, the list changes its order now and then, some objects are off, and 20 name a mesh that is built
// only later: until then nobody may hit them, from then on everybody must, also when the structure was only updated in between.
// Rays ask every object of the list for itself (rt_spots.metal). The switch goes on and off as in a running game.
// Then a scene is built in full while meshes are missing or empty and objects are flat, and all of them come with an update: rays must meet them.
// Planted: such places without the stand-in's triangle; it only prints whether Metal loses them. Planted too: a shader that takes the place for the object's number must be wrong. Needs XN_GPU_LEASE_HELD=1; at most 768 MiB.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include "mem.h"
#include "mem_limit.h"
#include "exec.h"
#include "xn_rt_shaders.h"

extern uint32_t g_xn_rt_places, g_xn_rt_places_bare;
extern uint64_t g_xn_rt_places_did[2];
enum { MANY = 1500, SHAPES = 18, LATE = 13, LIST_PAGES = 8, PAGES = 64, FRAMES = 120,
       OUT = 1 * MEM_PAGE, INDICES = 2 * MEM_PAGE, POINTS = 3 * MEM_PAGE, LIST = 4 * MEM_PAGE, SCENE = 16 * MEM_PAGE, SHAPE = 24 * MEM_PAGE };
static Mem *mem;
static Exec *ex;
static uint64_t io;
static uint32_t fails;
static _Atomic uint32_t faults;
typedef struct { uint64_t out, scene, list; uint32_t count, number; } Ask;
typedef struct { uint32_t number, ran, ghost, missed, far, id, row, first; } Out;
typedef struct { float row[12]; uint32_t id_mask, at_flags; uint64_t shape; } Instance;   // D3D12_RAYTRACING_INSTANCE_DESC
_Static_assert(MANY * sizeof(Instance) <= LIST_PAGES * MEM_PAGE, "room");
#define CHECK(c, ...) do { if (!(c)) { fails++; if (fails < 20) { printf("FAIL line %d: %s: ", __LINE__, #c); printf(__VA_ARGS__); puts(""); } } } while (0)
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
static void submit(ExecStream *s) { memLimitCheck(); s->version = EXEC_VERSION; if (!execSubmit(ex, 0, s)) stop("a submit was refused"); execDrain(ex); }
static ExecHandle pipe_[2];
static uint32_t number, seed = 3;
static Instance list[MANY], next_[MANY];
static uint8_t there[SHAPES];   // has a triangle
static float rnd(float a) { seed = seed * 1664525u + 1013904223u; return ((float)(seed >> 8) / 16777216.0f - 0.5f) * 2.0f * a; }
static uint32_t cell;
// Every object has a cell of its own, 4 m apart, so that no ray at one can meet another.
static void object(Instance *o, uint32_t shape, float cam) {
  const uint32_t c = cell++;
  *o = (Instance){{1, 0, 0, (float)(c % 97) * 4.0f + rnd(0.5f) + cam, 0, 1, 0, (float)(c / 97) * 4.0f + rnd(0.5f), 0, 0, 1, rnd(20)}, 0xff000000u | (c & 0xffffffu), 0, io + SHAPE + shape * (uint64_t)MEM_PAGE};
}
static void shapeOf(uint32_t i, uint32_t corners) {
  there[i] = corners != 0u;
  const float d = 1.0f + 0.1f * (float)i, v[9] = {0, 0, 0, d + 1, 0, 0, 0, d + 1, 0};
  float w[9]; memcpy(w, v, sizeof w);
  guest(io + POINTS + i * 64ull, w, sizeof w, 1);
  const ExecRtGeom g = {.vertex_va = io + POINTS + i * 64ull, .vertex_stride = 12, .vertex_count = 3, .vertex_format = 6, .index_va = io + INDICES, .index_count = corners, .index_format = 57, .geom_flags = EXEC_RT_GEOM_OPAQUE};
  const ExecBuildAS b = {.dst_va = io + SHAPE + i * (uint64_t)MEM_PAGE, .type = EXEC_RT_TYPE_BLAS, .blas_builder = EXEC_RT_BUILDER_BUILD, .geom_count = 1};
  const ExecOp op = {EXEC_OP_BUILD_AS, 0};
  submit(&(ExecStream){.nops = 1, .ops = &op, .nbuild_as = 1, .build_as = &b, .nrt_geoms = 1, .rt_geoms = &g});
}
static void shape(uint32_t i) { shapeOf(i, 3); }
static Out frame(uint32_t n, int which) {
  for (uint32_t i = 0; i < n; i++) list[i].at_flags = !there[(list[i].shape - io - SHAPE) / MEM_PAGE] || list[i].row[0] == 0.0f;   // not there yet, or flat: rays pass
  guest(io + LIST, list, n * sizeof *list, 1);
  Out o = {0};
  guest(io + OUT, &o, sizeof o, 1);
  const ExecBuildAS b = {.dst_va = io + SCENE, .type = EXEC_RT_TYPE_TLAS, .instances_va = io + LIST, .instance_count = n};
  const Ask ask = {io + OUT, io + SCENE, io + LIST, n, ++number};
  const ExecBind bind = {.compute = {.user_at = 0, .user_words = 8}, .view_heap = io, .sampler_heap = io};
  const ExecDispatch d = {.pipeline = pipe_[which], .bind = 0, .count = {2, MANY / 64 + 1, 1}};
  const ExecBarrier all = {.after = EXEC_STAGE_ALL, .before = EXEC_STAGE_ALL};
  const ExecOp op[] = {{EXEC_OP_BUILD_AS, 0}, {EXEC_OP_BARRIER, 0}, {EXEC_OP_DISPATCH, 0}};
  submit(&(ExecStream){.nops = 3, .ops = op, .nbarriers = 1, .barriers = &all, .nbuild_as = 1, .build_as = &b, .ndispatches = 1, .dispatches = &d, .nbinds = 1, .binds = &bind,
                       .upload = (const uint8_t *)&ask, .upload_bytes = sizeof ask});
  guest(io + OUT, &o, sizeof o, 0);
  return o;
}
static uint32_t wrong(const Out *o) { return o->ghost + o->missed + o->far + o->id + o->row; }

// 10 objects of a mesh nobody built, 10 of an empty one, 10 flat ones, from a full build on. Two updates later all are there.
static uint32_t comeLate(uint32_t n, float cam, int bare, uint32_t missing, uint32_t empty) {
  g_xn_rt_places_bare = (uint32_t)bare;
  __atomic_store_n(&g_xn_rt_places, 0u, __ATOMIC_RELAXED);
  shapeOf(empty, 0);
  for (uint32_t k = 0; k < 30; k++) {
    object(&list[1000 + k], k < 10 ? missing : k < 20 ? empty : 10u, cam);
    if (k >= 20) list[1000 + k].row[0] = list[1000 + k].row[5] = list[1000 + k].row[10] = 0.0f;
  }
  Out o = frame(n, 0);
  CHECK(!wrong(&o), "bare %d: before", bare);
  __atomic_store_n(&g_xn_rt_places, 1u, __ATOMIC_RELAXED);
  uint32_t lost = 0;
  for (int f = 0; f < 6; f++) {
    if (f == 3) {
      shape(missing); shape(empty);
      for (uint32_t k = 20; k < 30; k++) list[1000 + k].row[0] = list[1000 + k].row[5] = list[1000 + k].row[10] = 1.0f;
    }
    const uint64_t was = g_xn_rt_places_did[f ? 0 : 1];
    o = frame(n, 0);
    CHECK(o.ran && o.number == number, "bare %d, frame %d: the shader did not run", bare, f);
    CHECK(g_xn_rt_places_did[f ? 0 : 1] == was + 1u, "bare %d, frame %d must be %s", bare, f, f ? "an update" : "a full build");
    if (bare) lost += wrong(&o);
    else CHECK(!wrong(&o), "come late, frame %d: %u hit that must not be, %u missed, %u at another distance, %u under another number, %u with another row; one of them is %u", f, o.ghost, o.missed, o.far, o.id, o.row, o.first);
  }
  g_xn_rt_places_bare = 0u;
  return lost;
}

int main(int argc, char **argv) { @autoreleasepool {
  (void)argc;
  setvbuf(stdout, NULL, _IOLBF, 0);
  if (!getenv("XN_GPU_LEASE_HELD")) { fprintf(stderr, "run it under the GPU lock\n"); return 2; }
  setenv("XNATIVE_HW_RT", "only", 1);
  id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
  memLimitStart(dev, 768);
  NSData *lib = [NSData dataWithContentsOfFile:[[@(argv[0]) stringByDeletingLastPathComponent] stringByAppendingString:@"/rt_spots0.metallib"]], *lib1 = [NSData dataWithContentsOfFile:[[@(argv[0]) stringByDeletingLastPathComponent] stringByAppendingString:@"/rt_spots1.metallib"]];
  if (!lib || !lib1) stop("a metallib is missing beside the program");
  MemErr me = MEM_OK;
  static uint32_t pages[PAGES], gone[PAGES];
  if (!(mem = memCreateWithResidency((__bridge void *)dev, &me, 0))) return MEM_LIMIT_BROKEN;
  memSetGpuFallback(mem, 1);
  if (memReserve(mem, 0, (uint64_t)PAGES * MEM_PAGE, MEM_PAGE, MEM_LO, MEM_HI, &io) != MEM_OK || memPages(mem, PAGES, 1, pages) != MEM_OK) return MEM_LIMIT_BROKEN;
  for (uint32_t i = 0; i < PAGES; i++) { pages[i] = pages[0] + i; gone[i] = MEM_NONE; }
  if (memMap(mem, io, pages, PAGES, MEM_W) != MEM_OK) return MEM_LIMIT_BROKEN;
  ExecConfig ec = {.flags = EXEC_CHECK_FATAL, .queues = 2, .view_rows = 256, .sampler_rows = 16, .ended = on_ended, .fault = on_fault};
  ExecErr ee = EXEC_OK;
  setenv("XNATIVE_RT_PLACES", "0", 1);   // started switched off: the same ray shaders must find the same objects
  if (!(ex = execCreate((__bridge void *)dev, mem, &ec, &ee))) return MEM_LIMIT_BROKEN;
  mem_limit_idle = limit_idle;
  CHECK(!g_xn_rt_places, "XNATIVE_RT_PLACES=0 was not read");
  const ExecOp op = {EXEC_OP_MAP, 0};
  const ExecMap mp = {.va = io, .pages = PAGES};
  submit(&(ExecStream){.nops = 1, .ops = &op, .nmaps = 1, .maps = &mp, .npage_list = PAGES, .page_list = pages});
  char why[160] = "";
  ExecPipelineDesc own = {.compute_lib = lib.bytes, .compute_bytes = lib.length, .group = {32, 1, 1}, .guest_group = {32, 1, 1}, .guest_hash = {0, 0, XN_RT_LEAKPLUG_TRACE},
                          .stage_stores = XN_STAGE_STORES_KNOWN | XN_STAGE_STORES_MEM};
  own.key[0] = 1;
  if (!(pipe_[0] = execPipeline(ex, &own, why))) stop(why);
  own.compute_lib = lib1.bytes; own.compute_bytes = lib1.length; own.key[0] = 2;
  if (!(pipe_[1] = execPipeline(ex, &own, why))) stop(why);

  uint16_t corner[4] = {0, 1, 2, 0};
  guest(io + INDICES, corner, sizeof corner, 1);
  for (uint32_t i = 0; i < LATE; i++) shape(i);
  uint32_t n = MANY - 40;
  for (uint32_t i = 0; i < n; i++) object(&list[i], i < 10 ? i : 10 + i % 3, 0);   // ten meshes with one object each tell the camera's motion
  float cam = 0;
  uint32_t planted = 0, late_updates = 0;
  for (int f = -15; f < FRAMES; f++) {
    const int on = f >= 0 && (f < 40 || f >= 60);   // off for the first 15 frames and for 20 later on
    __atomic_store_n(&g_xn_rt_places, (uint32_t)on, __ATOMIC_RELAXED);
    for (uint32_t i = 0; i < n; i++) list[i].row[3] += 0.4f;
    cam += 0.4f;
    for (uint32_t i = 100; i < 190; i++) list[i].row[11] += 0.3f;
    for (uint32_t k = 0; k < 3; k++) object(&list[200 + (uint32_t)(f * 7 + k * 300) % 1000], 10 + k, cam);
    for (uint32_t k = 0; k < 4; k++) list[20 + k].id_mask = (list[20 + k].id_mask & 0xffffffu) | ((f / 5 + (int)k) & 1 ? 0xff000000u : 0u);   // off and on again
    if (f == 3) for (uint32_t k = 0; k < 20; k++) object(&list[n++], LATE, cam);
    if (f == 6) shape(LATE);
    if (f % 11 == 10) { memcpy(next_, list, sizeof next_); for (uint32_t i = 0; i < n; i++) list[i] = next_[(i + 37u) % n]; for (uint32_t i = 0; i < n; i++) next_[(i + 37u) % n] = list[i]; }
    const uint64_t was[2] = {g_xn_rt_places_did[0], g_xn_rt_places_did[1]};
    const Out o = frame(n, 0);
    const uint64_t up = g_xn_rt_places_did[0] - was[0], full = g_xn_rt_places_did[1] - was[1];
    CHECK(o.ran && o.number == number, "frame %d: the shader did not run", f);
    CHECK(!wrong(&o), "frame %d (%s): of %u objects %u hit that must not be, %u missed, %u at another distance, %u under another number, %u with another row; one of them is %u", f, up ? "update" : full ? "full" : "as before", n, o.ghost, o.missed, o.far, o.id, o.row, o.first);
    CHECK(up + full == (on ? 1u : 0u), "frame %d: %llu updates, %llu full", f, (unsigned long long)up, (unsigned long long)full);
    if (f == -1 || f == 59) {   // off: the test only shows something when the game's own ids are not the numbers in the list
      uint32_t other = 0;
      for (uint32_t i = 0; i < n; i++) other += (list[i].id_mask & 0xffffffu) != i;
      CHECK(other > 30, "only %u objects have an id that is not their number", other);
    }
    if (f == 0 || f == 60) CHECK(full == 1, "frame %d must be a full build", f);
    late_updates += f == 6 && up;
    if (up && f % 5 == 4) { const Out p = frame(n, 1); planted += p.id; }
  }
  CHECK(late_updates == 1, "the late mesh must come with an update, or the test shows nothing");
  CHECK(planted > 100, "the planted fault was not seen: %u", planted);
  CHECK(g_xn_rt_places_did[0] > 5 * g_xn_rt_places_did[1], "%llu updates, %llu full", (unsigned long long)g_xn_rt_places_did[0], (unsigned long long)g_xn_rt_places_did[1]);
  comeLate(n, cam, 0, 14, 15);
  printf("without the stand-in: %u objects wrong in three frames\n", comeLate(n, cam, 1, 16, 17));
  CHECK(!atomic_load(&faults), "the engine reported %u faults", atomic_load(&faults));
  printf("updates %llu, full %llu, planted fault seen %u times\n", (unsigned long long)g_xn_rt_places_did[0], (unsigned long long)g_xn_rt_places_did[1], planted);
  submit(&(ExecStream){.nops = 1, .ops = &op, .nmaps = 1, .maps = &mp, .npage_list = PAGES, .page_list = gone});
  mem_limit_idle = NULL;
  execDestroy(ex); ex = NULL;
  memRelease(mem, io, (uint64_t)PAGES * MEM_PAGE);
  memFree(mem, pages[0], PAGES);
  memDestroy(mem);
  puts(fails ? "test_rt_spots_gpu: FAIL" : "test_rt_spots_gpu: PASS");
  return memLimitRc(fails ? 1 : 0);
} }
