// A ray scene stays on when an object goes away, whatever happens to it (XNATIVE_RT_SCENE_HOLD, on by default).
// Through the real executor: objects and scenes are built, one object is replaced, copied over, freed or thrown out of our cache,
// and a shader then traces the scene that was built before. Object A stands at x 0, B at x 10, both 10 away; the new B is 20 away.
//
// What D3D12 asks: a scene is valid until an object in it is built again or its memory is reused, so an object that is not in the
// scene can go at any time. When the game itself changes an object that is in it, D3D12 wants the scene built again first and
// promises nothing; we then show the old object ("inferred" below: it is what the scene was built from, and cannot read freed memory).
//
// usage: test_ray_scene_held_gpu          every case in a process of its own: with the switch, without it, and with planted faults
//        test_ray_scene_held_gpu <case>   that case, with the environment as it is
// Exit 0 pass, 1 fail, 77 no Metal 4. With XNATIVE_RT_HOLD_POISON=1 whatever is let go is overwritten at once.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
#include "exec.h"
#include "exec_dev.h"
#include "exec_rt.h"
#include "mem.h"
#include "mem_limit.h"
#include "xn_alarm.h"
#include "xn_rt_shaders.h"

enum { PAGES = 64, P_IDX = 1, P_WIDE = 28, P_WIDE_IDX = 34, P_INST = 40, P_OUT = 41, P_LABEL = 42, P_SCENE = 43, MANY = 131072, SOME = 4096, OPS = 128 };
static Mem *M;
static Exec *E;
static uint64_t base;
static ExecHandle pipe_;
static _Atomic int faults;
static int bad;
static void on_fault(void *c, const char *name, const char *detail) {
  (void)c;
  fprintf(stderr, "[exec-fault] %s: %s\n", name, detail ? detail : "");
  atomic_fetch_add(&faults, 1);
}
#define DIE(...) do { fprintf(stderr, "setup: " __VA_ARGS__); fputc('\n', stderr); _exit(128); } while (0)
static uint64_t at(uint32_t page) { return base + (uint64_t)page * MEM_PAGE; }
static void put(uint64_t va, const void *p, uint64_t n) { uint64_t b = 0; if (!memHostWrite(M, va, p, n, &b)) DIE("host write"); }
static int limit_idle(uint64_t ns) { return execWaitIdleNoFault(E, ns) || execIsDead(E); }

// One stream at a time; it lives until the drain.
static struct {
  ExecOp op[OPS]; ExecBuildAS build[OPS]; ExecRtGeom geom[OPS]; ExecCopyAS copy[OPS]; ExecLabel label;
  ExecDispatch disp; ExecBind bind; struct { uint64_t scene, out; } args;
  uint32_t n, nb, ng, nc, nd, nl;
} W;
// Objects need no memory of their own here: with only our ray scenes, a build writes nothing there. So their addresses can be far apart.
static uint64_t obj(uint32_t test, uint32_t k) { return 0x4000000000ull + ((uint64_t)test * 64 + k) * (64ull << 20); }
enum { SHAPE_A, SHAPE_B, SHAPE_B2, SHAPE_WIDE };   // triangles in page 0; wide: A and SOME - 1 others beside it, all different
static void object(uint64_t va, uint32_t shape, uint32_t tris) {
  W.geom[W.ng] = (ExecRtGeom){.vertex_va = at(0) + shape * 36u, .vertex_stride = 12, .vertex_count = 3, .vertex_format = 6, .index_va = at(P_IDX),
                              .index_count = tris * 3u, .index_format = 42, .geom_flags = EXEC_RT_GEOM_OPAQUE};
  if (shape == SHAPE_WIDE) { W.geom[W.ng].vertex_va = at(P_WIDE); W.geom[W.ng].vertex_count = 3 + 46 * 46; W.geom[W.ng].index_va = at(P_WIDE_IDX); }
  W.build[W.nb] = (ExecBuildAS){.dst_va = va, .type = EXEC_RT_TYPE_BLAS, .flags = EXEC_RT_BUILD_PREFER_FAST_TRACE, .blas_builder = EXEC_RT_BUILDER_BUILD,
                                .first_geom = W.ng++, .geom_count = 1};
  W.op[W.n++] = (ExecOp){EXEC_OP_BUILD_AS, W.nb++};
}
static void copy(uint64_t to, uint64_t from) {
  W.copy[W.nc] = (ExecCopyAS){.dst_va = to, .src_va = from, .mode = EXEC_RT_COPY_CLONE};
  W.op[W.n++] = (ExecOp){EXEC_OP_COPY_AS, W.nc++};
}
static uint64_t scene_va(uint32_t k) { return at(P_SCENE + k); }
static void scene(uint32_t k, const uint64_t *objs, uint32_t n) {   // the instance list is written now: one per scene
  struct { float m[12]; uint32_t id_mask, contrib_flags; uint64_t blas; } d[4];
  _Static_assert(sizeof d[0] == 64, "D3D12_RAYTRACING_INSTANCE_DESC");
  for (uint32_t i = 0; i < n; i++) {
    memset(&d[i], 0, sizeof d[i]);
    d[i].m[0] = d[i].m[5] = d[i].m[10] = 1.0f;
    d[i].id_mask = i | 0xff000000u;
    d[i].blas = objs[i];
  }
  put(at(P_INST) + k * 256u, d, n * sizeof d[0]);
  W.build[W.nb] = (ExecBuildAS){.dst_va = scene_va(k), .type = EXEC_RT_TYPE_TLAS, .flags = EXEC_RT_BUILD_PREFER_FAST_TRACE,
                                .instances_va = at(P_INST) + k * 256u, .instance_count = n};
  W.op[W.n++] = (ExecOp){EXEC_OP_BUILD_AS, W.nb++};
}
static void trace(uint32_t k) {
  W.args.scene = scene_va(k); W.args.out = at(P_OUT);
  W.bind = (ExecBind){.compute = {.user_at = 0, .user_words = sizeof W.args / 4u}};
  W.disp = (ExecDispatch){.pipeline = pipe_, .count = {1, 1, 1}};
  W.op[W.n++] = (ExecOp){EXEC_OP_DISPATCH, 0}; W.nd = 1;
}
static void go(void) {
  memLimitCheck();
  if (!W.n) { W.label = (ExecLabel){.va = at(P_LABEL), .value = 1, .bytes = 4}; W.op[W.n++] = (ExecOp){EXEC_OP_LABEL, 0}; W.nl = 1; }
  if (W.n > OPS) DIE("too many ops");
  ExecStream s = {.version = EXEC_VERSION, .nops = W.n, .ops = W.op, .nbuild_as = W.nb, .build_as = W.build, .nrt_geoms = W.ng, .rt_geoms = W.geom,
                        .ncopy_as = W.nc, .copy_as = W.copy, .ndispatches = W.nd, .dispatches = &W.disp, .nbinds = W.nd, .binds = &W.bind,
                        .nlabels = W.nl, .labels = &W.label, .upload = (const uint8_t *)&W.args, .upload_bytes = W.nd ? sizeof W.args : 0};
  if (!execSubmit(E, 0, &s)) DIE("the stream was refused");
  execDrain(E);
  memset(&W, 0, sizeof W);
  if (atomic_load(&faults)) DIE("a fault");
}

static XnAlarmState alarm_(void) { XnAlarmState s; xnAlarmGet(XN_ALARM_RAY_BLIND, &s); return s; }
static int dark;   // the last trace met no scene at all
static int others;   // another scene really is dark or lacks a mesh: the alarm may speak for that one too
static void look(const char *name, uint32_t k, float a, float b) {   // traces scene k; a, b: what the two rays must find
  const float none[2] = {-9, -9}; put(at(P_OUT), none, sizeof none);
  const uint64_t was = alarm_().bad;
  trace(k); go();
  float got[2]; uint64_t e = 0;
  if (!memHostRead(M, at(P_OUT), got, sizeof got, &e)) DIE("host read");
  const int ok = got[0] == a && got[1] == b;
  dark = got[0] == -2.0f;
  printf("  %-44s A %5.1f  B %5.1f  alarm %llu  %s\n", name, (double)got[0], (double)got[1], (unsigned long long)(alarm_().bad - was), ok ? "ok" : dark ? "DARK" : "WRONG");
  bad += !ok;
  if (dark ? alarm_().bad == was : !others && alarm_().bad != was) { printf("  WRONG: the alarm ray_blind does not agree with the shader\n"); bad += 100; }
}
static void must(int ok, const char *what) { if (!ok) { printf("  WRONG: %s\n", what); bad++; } }

static int there(uint64_t obj_va) {   // does a new scene with this object alone find it at 10?
  const float none[2] = {-9, -9}; put(at(P_OUT), none, sizeof none);
  scene(4, &obj_va, 1); trace(4); go();
  float got[2]; uint64_t e = 0;
  if (!memHostRead(M, at(P_OUT), got, sizeof got, &e)) DIE("host read");
  if (got[0] != 10 && got[0] != -1) { printf("  WRONG: neither there nor gone: %.1f\n", (double)got[0]); bad++; }
  return got[0] == 10;
}
static void pass_time(uint64_t scenes_of, const uint64_t *also, uint64_t builds) {   // 20 submissions of 16 scenes and one object
  for (uint32_t f = 0; f < 20; f++) {
    for (uint32_t k = 0; k < 15; k++) scene(k & 1, &scenes_of, 1);
    scene(2, also ? also : &scenes_of, 1);
    object(builds, SHAPE_B, 1); go();
  }
}
static int only_;
extern uint64_t g_xn_rt_off_slim;   // exec_rt.m
extern void xnProfNoteFrame(uint64_t fno, uint64_t draws);
// RT_OFF: one object of MANY triangles, all but the last `few` at ray A, those at ray B; whether each kind lives is said for every frame. Each update must show both at once.
static uint32_t empty_f;
static void empty_frame(uint64_t va, BOOL build, BOOL a, BOOL b, float *got) {
  enum { P_CORNERS = 27 };
  xnProfNoteFrame(empty_f++, 100);
  const float x = a ? 1.0f : 0.0f, y = b ? 1.0f : 0.0f;
  const float t[18] = {0, 0, 10 * x, x, 0, 10 * x, 0, x, 10 * x, 10 * y, 0, 10 * y, 11 * y, 0, 10 * y, 10 * y, y, 10 * y};
  put(at(P_CORNERS), t, sizeof t);
  object(va, SHAPE_A, MANY);
  W.geom[W.ng - 1u].vertex_va = at(P_CORNERS); W.geom[W.ng - 1u].vertex_count = 6;
  ExecBuildAS *q = &W.build[W.nb - 1u];
  q->flags = EXEC_RT_BUILD_PREFER_FAST_TRACE | EXEC_RT_BUILD_ALLOW_UPDATE;
  if (!build) { q->flags |= EXEC_RT_BUILD_PERFORM_UPDATE; q->src_va = va; }
  for (uint32_t k = 0; k < 5; k++) scene(k, &va, 1);   // as many as the game builds in a frame
  go();
  trace(4); go();
  uint64_t e = 0;
  if (!memHostRead(M, at(P_OUT), got, 8, &e)) DIE("host read");
}
static void empty_index(uint32_t few) {
  uint32_t *idx = malloc(MANY * 12u);
  for (uint32_t i = 0; i < MANY * 3u; i++) idx[i] = i % 3u + (i / 3u >= MANY - few ? 3u : 0u);
  put(at(P_IDX), idx, MANY * 12u); free(idx);
}
static void empty_case(void) {
  float g[2]; uint32_t wrong = 0;
  // As met in the game: built while everything in it was empty, alive in the next frame. The last triangle must be there at once.
  empty_index(1);
  for (uint32_t n = 0; n < 6; n++) { empty_frame(obj(21, n), YES, NO, NO, g); wrong += g[0] != -1 || g[1] != -1; empty_frame(obj(21, n), NO, YES, YES, g); wrong += g[0] != 10 || g[1] != 10; }
  printf("  built empty, alive in the next frame: wrong %u of 12\n", wrong);
  must(!wrong, "a triangle is missing in an object that came alive");
  // Steady for a while: built anew without them. Then a few live again, in the same frame.
  wrong = 0; empty_index(500);
  const uint64_t was = g_xn_rt_off_slim, va = obj(21, 8);
  empty_frame(va, YES, NO, NO, g);
  for (uint32_t f = 0; f < 30; f++) { empty_frame(va, NO, NO, NO, g); wrong += g[0] != -1 || g[1] != -1; }
  const uint64_t slim = g_xn_rt_off_slim - was;
  for (uint32_t f = 0; f < 12; f++) { empty_frame(va, NO, NO, f & 1u, g); wrong += g[0] != -1 || g[1] != ((f & 1u) ? 10 : -1); }
  printf("  steady: built anew without the empty ones %llu times; then 500 live again and vanish: wrong %u\n", (unsigned long long)slim, wrong);
  must(!wrong, "a borrowed place does not show"); must(slim == 1, "not built anew exactly once");
  // Not steady: everything comes and goes. It keeps its full tree, so nothing is ever missing.
  wrong = 0; empty_index(1);
  const uint64_t vb = obj(21, 9), before = g_xn_rt_off_slim;
  empty_frame(vb, YES, NO, NO, g);
  for (uint32_t f = 0; f < 40; f++) { const BOOL on_ = f % 10u == 1u; empty_frame(vb, NO, on_, on_, g); wrong += g[1] != (on_ ? 10 : -1); }
  printf("  comes and goes: wrong %u, built without %llu times\n", wrong, (unsigned long long)(g_xn_rt_off_slim - before));
  must(!wrong && g_xn_rt_off_slim == before, "an object that comes and goes lost its full tree");
}
// The table of scenes grows: three new ones in every submission, and rays into each at once. Then one place written twice in a submission: the last one counts.
extern uint32_t g_xn_rt_count_late;   // exec_rt.m
static float table_ray(uint64_t scene_at, uint32_t ray) {
  const float none[2] = {-9, -9}; put(at(P_OUT), none, sizeof none);
  trace(0); W.args.scene = scene_at; go();
  float got[2]; uint64_t e = 0;
  if (!memHostRead(M, at(P_OUT), got, sizeof got, &e)) DIE("host read");
  return got[ray];
}
static uint64_t table_scene(uint32_t k, uint32_t list, uint64_t object_at) {   // scene k of up to 64, the instance list in a place of its own
  scene(list, &object_at, 1);
  return W.build[W.nb - 1u].dst_va = at(P_SCENE) + k * 1024u;
}
static void table_case(void) {
  const uint64_t a = obj(22, 0), b = obj(22, 1);
  uint32_t dark_ = 0, wrong = 0;
  g_xn_rt_count_late = getenv("RAY_COUNT_LATE") != NULL;
  object(a, SHAPE_A, 1); object(b, SHAPE_B, 1); go();
  for (uint32_t k = 0; k + 3 <= 63; k += 3) {
    uint64_t va[3];
    for (uint32_t j = 0; j < 3; j++) va[j] = table_scene(k + j, j, a);
    go();
    for (uint32_t j = 0; j < 3; j++) { const float d = table_ray(va[j], 0); dark_ += d == -2; wrong += d != 10 && d != -2; }
  }
  printf("  63 new scenes, three in a submission: %u dark, %u wrong\n", dark_, wrong);
  must(!dark_ && !wrong, "a new scene is not there in the first picture");
  wrong = 0;
  for (uint32_t f = 0; f < 40; f++) {
    uint64_t va = table_scene(f % 63u, 0, a); (void)table_scene(f % 63u, 1, b); go();
    wrong += table_ray(va, 1) != 10;
  }
  printf("  built twice in a submission: %u of 40 show the first\n", wrong);
  must(!wrong, "the second build of a scene is not the one that stays");
}
// The last update of an object brings everything back at once, 131,072 triangles for 2,048 places, and then only scenes are built. The one triangle at ray B is missing at first (nearly always); a few pictures later it has to be there, and
// stay. Then the title updates the object again: everything goes, and comes back.
static void last_update_case(void) {
  float g[2]; uint32_t missing = 0, never = 0, wrong = 0;
  empty_index(1);
  for (uint32_t n = 0; n < 4; n++) {
    const uint64_t va = obj(21, 10 + n), was = g_xn_rt_off_slim;
    empty_frame(va, YES, NO, NO, g);
    for (uint32_t f = 0; f < 30; f++) empty_frame(va, NO, NO, NO, g);
    if (g_xn_rt_off_slim != was + 1u) { printf("  object %u was not built without its empty triangles\n", n); wrong++; }
    empty_frame(va, NO, YES, YES, g);
    if (g[0] != 10) wrong++;
    missing += g[1] != 10;
    for (uint32_t f = 0; f < 12; f++) {
      xnProfNoteFrame(empty_f++, 100);
      for (uint32_t k = 0; k < 5; k++) scene(k, &va, 1);
      go(); trace(4); go();
      uint64_t e = 0;
      if (!memHostRead(M, at(P_OUT), g, 8, &e)) DIE("host read");
      if (g[0] != 10) wrong++;
      if (f >= 8 && g[1] != 10) never++;
    }
    empty_frame(va, NO, NO, NO, g); wrong += g[0] != -1 || g[1] != -1;
    empty_frame(va, NO, YES, YES, g); wrong += g[0] != 10 || g[1] != 10;
  }
  printf("  last update: missing at first in %u of 4 objects, still missing eight pictures later %u, other faults %u\n", missing, never, wrong);
  must(missing, "nothing was missing, so nothing was tested"); must(!never, "a triangle stays missing after the last update"); must(!wrong, "another ray is wrong");
}
extern void xnProfNoteFrame(uint64_t fno, uint64_t draws);
// Three objects that move in every frame, two 50 away and one at 5, and what a ray finds of each: always this frame's shape.
static void turns_case(uint32_t tris) {
  enum { P_MOVE = 27, FRAMES = 24 };
  const uint64_t va[3] = {obj(20, tris > 1), obj(20, 2 + (tris > 1)), obj(20, 4 + (tris > 1))};
  const float stand[3] = {50, 50, 5};
  uint32_t late[3] = {0, 0, 0}, none = 0, worse = 0, first_late = 0;
  uint32_t was_late[3] = {0, 0, 0};
  for (uint32_t f = 0; f < FRAMES; f++) {
    xnProfNoteFrame(f, 100);
    const float z = 1.0f + (float)f * 0.5f;
    for (uint32_t k = 0; k < 3; k++) {
      const float t[9] = {0, 0, z, 1, 0, z, 0, 1, z};
      put(at(P_MOVE) + k * 64u, t, sizeof t);
      object(va[k], SHAPE_A, tris);
      W.geom[W.ng - 1u].vertex_va = at(P_MOVE) + k * 64u;
      ExecBuildAS *b = &W.build[W.nb - 1u];
      b->flags = EXEC_RT_BUILD_PREFER_FAST_TRACE | EXEC_RT_BUILD_ALLOW_UPDATE;
      if (f) { b->flags |= EXEC_RT_BUILD_PERFORM_UPDATE; b->src_va = va[k]; }
    }
    for (uint32_t k = 0; k < 3; k++) {
      scene(k, &va[k], 1);
      const float row[4] = {0, 0, 1, stand[k]};   // the third row: 50 or 5 along the ray
      put(at(P_INST) + k * 256u + 32u, row, sizeof row);
    }
    go();
    uint32_t n = 0;
    for (uint32_t k = 0; k < 3; k++) {
      trace(k); go();
      float got[2]; uint64_t e = 0;
      if (!memHostRead(M, at(P_OUT), got, sizeof got, &e)) DIE("host read");
      const float d = got[0] - stand[k];
      const int now = d == z, before = f && d == z - 0.5f;
      if (!now && !before) { printf("  WRONG: frame %u object %u: %.2f, not %.2f or the one before\n", f, k, (double)d, (double)z); worse++; }
      if (before) { late[k]++; n++; if (was_late[k]) worse++; if (!first_late) first_late = f; }
      was_late[k] = before != 0;
    }
    if (f >= 6 && n != 1) none++;
  }
  printf("  %u triangles: late %u, %u and near %u of %u frames, first in frame %u; frames without exactly one late %u, worse than one frame %u\n", tris, late[0], late[1], late[2], FRAMES, first_late, none, worse);
  must(!worse && !late[0] && !late[1] && !late[2], "late");
}
extern uint32_t g_xn_rt_full_pct, g_xn_rt_limit_mb;   // exec_rt.m
static BOOL on(int k) { return only_ == k; }
static int test_main(int argc, char **argv) {
  only_ = atoi(argv[1]);
  (void)argc;
  alarm(120);
  setenv("XNATIVE_HW_RT", "only", 1);
  setenv("XNATIVE_HW_RT_BUDGET_MB", "16", 1);   // the smallest: objects are thrown out of the cache past 36 MB
  @autoreleasepool {
    id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    if (!dev || ![dev supportsFamily:MTLGPUFamilyMetal4]) return 77;
    memLimitStart(dev, 3072);
    MemErr me; ExecErr ee;
    if (!(M = memCreate((__bridge void *)dev, &me))) DIE("memCreate: %s", memText(me));
    const ExecConfig c = {.queues = 2, .view_rows = 256, .sampler_rows = 8, .fault = on_fault};
    if (!(E = execCreate((__bridge void *)dev, M, &c, &ee))) DIE("execCreate: %d", ee);
    mem_limit_idle = limit_idle;
    static uint32_t page[PAGES];
    if (memReserve(M, 0, (uint64_t)PAGES * MEM_PAGE, MEM_PAGE, MEM_LO, MEM_HI, &base) != MEM_OK || memPages(M, PAGES, 1, page) != MEM_OK) DIE("memory");
    for (uint32_t i = 1; i < PAGES; i++) page[i] = page[0] + i;
    if (memMap(M, base, page, PAGES, MEM_R | MEM_W) != MEM_OK) DIE("memMap");
    const ExecOp mop = {EXEC_OP_MAP, 0}; const ExecMap mp = {.va = base, .pages = PAGES};
    ExecStream ms = {.version = EXEC_VERSION, .nops = 1, .ops = &mop, .nmaps = 1, .maps = &mp, .npage_list = PAGES, .page_list = page};
    if (!execSubmit(E, 0, &ms)) DIE("map");
    execDrain(E);
    NSData *lib = [NSData dataWithContentsOfFile:[[@(argv[0]) stringByDeletingLastPathComponent] stringByAppendingPathComponent:@"ray_scene_held.metallib"]];
    if (!lib) DIE("no metallib beside the test");
    // Named as one of the game's ray shaders that trace the Metal scene, so that the alarm watches it. It is one that runs our own text from the
    // start (kXnRtNative, CS_CollisionRaytraced): without a pack, one of kXnRtOwn has no version that sees the scene, and the alarm says so.
    const ExecPipelineDesc pd = {.compute_lib = lib.bytes, .compute_bytes = lib.length, .group = {2, 1, 1}, .guest_hash = {0, 0, 0xab71656851684a4dull}};
    char why[160] = "";
    if (!(pipe_ = execPipeline(E, &pd, why))) DIE("pipeline: %s", why);

    const float tri[3][9] = {{0, 0, 10, 1, 0, 10, 0, 1, 10}, {10, 0, 10, 11, 0, 10, 10, 1, 10}, {10, 0, 20, 11, 0, 20, 10, 1, 20}};
    put(at(0), tri, sizeof tri);
    uint32_t *idx = malloc(MANY * 12u);
    for (uint32_t i = 0; i < MANY * 3u; i++) idx[i] = i % 3u;
    put(at(P_IDX), idx, MANY * 12u);
    // Triangle 0 is A; the others are a sheet of small squares that share their corners.
    enum { SIDE = 46 };
    static float corner[3 + SIDE * SIDE][3];
    memcpy(corner, tri[0], 36);
    for (uint32_t y = 0; y < SIDE; y++) for (uint32_t x = 0; x < SIDE; x++) {
      float *c = corner[3 + y * SIDE + x]; c[0] = 100.0f + (float)x; c[1] = (float)y; c[2] = 10.0f + (float)((x * 7 + y * 3) % 5) * 0.1f;
    }
    idx[0] = 0; idx[1] = 1; idx[2] = 2;
    for (uint32_t i = 1; i < SOME; i++) {
      const uint32_t q = (i - 1) / 2 % ((SIDE - 1) * (SIDE - 1)), c = 3 + q / (SIDE - 1) * SIDE + q % (SIDE - 1);
      const uint32_t t[2][3] = {{c, c + 1, c + SIDE}, {c + 1, c + SIDE + 1, c + SIDE}};
      memcpy(idx + i * 3, t[(i - 1) & 1], 12);
    }
    put(at(P_WIDE_IDX), idx, SOME * 12u);
    put(at(P_WIDE), corner, sizeof corner);
    free(idx);

    const uint64_t a = obj(1, 0), b = obj(1, 1), big = obj(1, 2);
    const uint64_t ab[] = {a, b};
    const ExecRtHoldStats *h = &g_execRtHold;
    const char *sw = getenv("XNATIVE_RT_SCENE_HOLD");
    const BOOL hold = !sw || !*sw || atoi(sw) > 0;
    if (on(0)) { object(a, SHAPE_A, 1); object(b, SHAPE_B, 1); scene(0, ab, 2); look("nothing happens", 0, 10, 10); }
    // Another object goes, in the submission of the scene.
    if (on(1)) { object(a, SHAPE_A, 1); object(b, SHAPE_B, 1); scene(0, &a, 1); object(b, SHAPE_B2, SOME); look("another object is replaced", 0, 10, -1); }
    if (on(2)) { object(a, SHAPE_A, 1); object(b, SHAPE_B, 1); object(big, SHAPE_B2, SOME); scene(0, &a, 1); copy(b, big); look("another object is copied over", 0, 10, -1); }
    if (on(3)) { object(a, SHAPE_A, 1); object(b, SHAPE_B, 1); scene(0, &a, 1); go(); execInvalidateRt(E, b, 65536); look("another object is freed", 0, 10, -1); }
    if (on(4)) { object(a, SHAPE_A, 1); object(b, SHAPE_B, 1); scene(0, &a, 1); go(); object(b, SHAPE_B2, SOME); look("another is replaced, the scene is finished", 0, 10, -1); }
    // Our own cache is full: past 36 MB the one used longest ago goes. x is older than the scene, or it is A itself.
    // The cache keeps half as much again (execRtKeepLimit), so the limit is set to 21 MB, which gives about 32 MB.
    if (on(5) || on(6)) {
      const BOOL own = on(6);
      g_xn_rt_full_pct = 101u; g_xn_rt_limit_mb = 21u;
      if (own) object(a, SHAPE_A, SOME); else object(big, SHAPE_B2, MANY / 4);
      go();
      for (uint32_t k = 0; k < 7; k++) { object(obj(2, k), SHAPE_B2, MANY / 4); go(); }   // 4 MB each
      if (!own) { object(a, SHAPE_A, SOME); scene(3, &a, 1); go(); }   // in use before, so it is not the oldest
      scene(0, &a, 1);
      for (uint32_t k = 7; k < (own ? 10 : 8); k++) object(obj(2, k), SHAPE_B2, MANY / 4);
      look(own ? "our cache throws out the scene's object" : "our cache throws out another object", 0, 10, -1);
      scene(1, own ? &a : &big, 1); trace(1);
      const float none[2] = {-9, -9}; put(at(P_OUT), none, sizeof none); go();
      float got[2]; uint64_t e = 0; memHostRead(M, at(P_OUT), got, sizeof got, &e);
      must(got[0] == -1 && got[1] == -1, "the object this case is about was not thrown out");
      others = 1;   // scene 1 names the object that is gone
      scene(2, &a, 1); if (!own) look("  the scene's own object is still there", 2, 10, -1);
    }
    // What threw A out in case 6 leaves it there while the Mac has room (17). At half as much again the limit holds, also on a full Mac where everything
    // was used just now (18). B has A's shape; no scene names it before the end, so it is the one used longest ago.
    if (on(17) || on(18)) {
      g_xn_rt_full_pct = on(17) ? 101u : 1u;
      object(a, SHAPE_A, SOME); object(b, SHAPE_A, SOME); go();
      for (uint32_t k = 0; k < 20; k++) {
        object(obj(2, k), SHAPE_B2, MANY / 4); go();
        if (k != 9 && k != 19) continue;
        scene(k == 9 ? 0 : 1, k == 9 ? &a : &b, 1); trace(k == 9 ? 0 : 1);
        const float none[2] = {-9, -9}; put(at(P_OUT), none, sizeof none); go();
        float got[2]; uint64_t e = 0; memHostRead(M, at(P_OUT), got, sizeof got, &e);
        printf("  %s, %u objects of 4 MB: the first one %5.1f\n", on(17) ? "room in the Mac's memory" : "a full Mac", k + 1u, got[0]);
        if (k == 9 && on(17)) must(got[0] == 10, "an object was thrown out although the Mac has room");
        if (k == 19) must(got[0] == -1, "the limit does not hold");
      }
    }
    // The copy that saves memory. The scene must not go with the old object after 32 submissions.
    if (on(7)) {
      object(a, SHAPE_WIDE, SOME); object(b, SHAPE_B, 1); scene(0, &a, 1); go();
      for (uint32_t k = 0; k < 20; k++) { object(big, SHAPE_B, 1); scene(1, &b, 1); go(); }
      for (uint32_t k = 0; k < 40; k++) { object(big, SHAPE_B, 1); go(); }
      look("an old scene, its object made smaller", 0, 10, -1);
    }
    // As met in the game: the object made smaller is not in the scene, and the scene is not built again for long. It stays on all the time, and the
    // old copy still goes, because the list says that the scene lacks it.
    if (on(16)) {
      object(a, SHAPE_WIDE, SOME); object(b, SHAPE_B, 1); scene(0, &b, 1); go();
      for (uint32_t k = 0; k < 20; k++) { object(big, SHAPE_B, 1); scene(1, &a, 1); go(); }   // in use elsewhere, as in the game
      for (uint32_t k = 0; k < 80; k++) {
        object(big, SHAPE_B, 1); scene(1, &a, 1); go();
        if (k % 10 == 9) look("an old scene, another object made smaller", 0, -1, 10);
      }
      if (hold) must(h->smaller_gone && h->not_in && !h->limit_hits, "the old copy was not let go");
    }
    // The game itself changes an object of the scene: inferred, see above.
    if (on(8)) { object(a, SHAPE_A, 1); object(b, SHAPE_B, 1); scene(0, ab, 2); object(b, SHAPE_B2, SOME); look("inferred: its object is replaced", 0, 10, 10); }
    if (on(9)) { object(a, SHAPE_A, 1); object(b, SHAPE_B, 1); scene(0, ab, 2); go(); execInvalidateRt(E, b, 65536); look("inferred: its object is freed", 0, 10, 10); }
    // The order of the game: the main scene first, four others, an object changes, rays into the main scene.
    if (on(10) || on(11)) for (uint32_t f = 0; f < 4; f++) {
      if (!f) { object(a, SHAPE_A, 1); object(b, SHAPE_B, 1); go(); }
      if (!f && getenv("RAY_SCENE_OFF")) xnAlarmPlantForTest("ray_scene", 0);   // the next scene built goes dark: the first
      scene(0, on(10) ? &a : ab, on(10) ? 1 : 2);
      for (uint32_t k = 1; k < 5; k++) scene(k, &a, 1);
      object(b, f & 1 ? SHAPE_B : SHAPE_B2, SOME << f);
      look(on(10) ? "five scenes, another object is replaced" : "five scenes, an object of the first is replaced", 0, 10, on(10) ? -1 : !f || !(f & 1) ? 10 : 20);
    }
    // An old scene that nobody builds again. b is in use elsewhere all the time, so only the list tells that the old scene lacks it.
    if (on(12) || on(13)) {
      object(a, SHAPE_A, 1); object(b, SHAPE_B, 1); scene(0, on(12) ? &a : &b, 1); scene(1, &b, 1); go();
      scene(1, &b, 1); object(b, SHAPE_B2, SOME); go();
      for (uint32_t k = 0; k < 40; k++) { scene(1, &b, 1); object(big, SHAPE_B, 1); go(); }
      look(on(12) ? "an old scene without the changed object" : "an old scene with the changed object", 0, on(12) ? 10 : -1, on(12) ? -1 : 10);
      if (hold && on(12)) must(h->kept && !h->now && h->not_in, "the old object was not let go");
      if (hold && on(13)) must(h->now, "the old object was let go");
    }
    // Past the limit (1 MB here) the oldest goes, and only its scene.
    if (on(14)) {
      for (uint32_t k = 0; k < 4; k++) { object(obj(3, k), SHAPE_WIDE, SOME); scene(k, (uint64_t[]){obj(3, k)}, 1); go(); }
      for (uint32_t k = 0; k < 4; k++) { object(obj(3, k), SHAPE_B2, MANY / 4); go(); }
      others = 1;   // the older scenes are dark
      look("past the limit: the newest scene", 3, 10, -1);
      const int was = bad; look("past the limit: the oldest scene goes dark", 0, 10, -1);
      if (dark) bad = was; else must(0, "the limit did nothing");
      must(h->limit_hits && h->scenes_off && h->max_bytes <= 1u << 20, "the limit was not counted or not kept");
    }
    // The title frees the memory of objects (exec_rt_freed.h): they go once no scene has named them for a while, and nothing else goes.
    if (on(19)) {
      const uint64_t named = obj(1, 3), again = obj(1, 4), paged = obj(1, 5), beside = paged + 65536, never = obj(1, 6);
      const uint64_t all[] = {a, b, named, again, paged, beside, never};
      for (uint32_t k = 0; k < 7; k++) object(all[k], SHAPE_A, 1);
      go();
      for (uint32_t k = 0; k < 7; k++) must(there(all[k]), "an object is missing before anything was freed");
      execFreedRt(E, b, 0); execFreedRt(E, named, 0); execFreedRt(E, again, 0);
      execFreedRt(E, paged, 65536);
      object(again, SHAPE_A, 1); go();   // the same address, handed out again
      pass_time(a, &named, big);
      must(there(named), "a scene still names it, and it went");
      must(there(a) && there(never) && there(beside), "an object went that was not freed");
      must(there(again), "it was built again after the free, and went");
      const int gone = !there(b) + !there(paged);
      printf("  %d of the 2 freed objects are gone\n", gone);
      must(gone == 2, "a freed object is still there");
      others = 1;
      pass_time(a, NULL, big);
      must(!there(named), "nothing names it any more, and it is still there");
      object(b, SHAPE_A, 1); go(); pass_time(a, NULL, big);
      must(there(b), "built at the address of one that went, it went as well");
      const uint64_t from = obj(1, 7), to = obj(1, 8);   // copied, then freed; the free is known here before the copy is encoded
      object(from, SHAPE_A, 1); go(); pass_time(a, NULL, big);
      execFreedRt(E, from, 0);
      for (uint32_t f = 0; f < 3; f++) { for (uint32_t k = 0; k < 15; k++) scene(k & 1, &a, 1); object(big, SHAPE_B, 1); go(); }
      copy(to, from); go();
      must(there(to), "the source went before its copy was made");
      pass_time(a, NULL, big);
      must(!there(from) && there(to), "after the copy: the source is still there, or the copy went with it");
    }
    if (on(21)) empty_case();
    if (on(23)) last_update_case();
    if (on(20)) { turns_case(1); turns_case(SOME); }
    if (on(22)) table_case();
    if (on(15)) {   // what it costs: 20 scenes, 100 objects changed per submission
      for (uint32_t f = 0; f < 60; f++) {
        for (uint32_t k = 0; k < 20 && f % 3 == 0; k++) scene(k, ab, 2);
        for (uint32_t k = 0; k < 100; k++) object(obj(4 + k / 60, k % 60), SHAPE_B, 1u << (f % 8));
        go();
      }
    }
    if (hold) printf("  kept %llu parts, at most %.2f MB, now %llu; limit %llu; lists %llu, not in %llu; overwritten %llu; %.2f us per change, %.2f us per look (%llu)\n",
                     (unsigned long long)h->kept, (double)h->max_bytes / 1048576.0, (unsigned long long)h->now, (unsigned long long)h->limit_hits, (unsigned long long)h->lists,
                     (unsigned long long)h->not_in, (unsigned long long)h->poisoned, h->changes ? (double)h->ns_change / 1e3 / (double)h->changes : 0,
                     h->drains ? (double)h->ns_drain / 1e3 / (double)h->drains : 0, (unsigned long long)h->drains);
    fflush(stdout);
    static uint32_t gone[PAGES];
    memset(gone, 0xff, sizeof gone);
    ms = (ExecStream){.version = EXEC_VERSION, .nops = 1, .ops = &mop, .nmaps = 1, .maps = &mp, .npage_list = PAGES, .page_list = gone};
    if (!execSubmit(E, 0, &ms)) DIE("unmap");
    execDrain(E);
    execDestroy(E); mem_limit_idle = NULL;
    memRelease(M, base, (uint64_t)PAGES * MEM_PAGE);
    memFree(M, page[0], PAGES);
    memDestroy(M);
  }
  return bad >= 100 ? 2 : bad != 0;   // 2: the alarm is wrong
}
extern char **environ;
static BOOL said_on;
// Runs one case in a process of its own; what it prints comes through only when asked for.
static int run(char *self, int k, const char *plant, const char *mb, BOOL hold, BOOL show) {
  char num[12]; snprintf(num, sizeof num, "%d", k);
  k == 15 ? unsetenv("XNATIVE_RT_HOLD_POISON") : setenv("XNATIVE_RT_HOLD_POISON", "1", 1);
  // Off is said with 0: these cases show what happened before. On is the default, or =1 when the test was started with it.
  if (!hold) setenv("XNATIVE_RT_SCENE_HOLD", "0", 1); else if (said_on) setenv("XNATIVE_RT_SCENE_HOLD", "1", 1); else unsetenv("XNATIVE_RT_SCENE_HOLD");
  plant ? setenv("XNATIVE_RT_HOLD_PLANT", plant, 1) : unsetenv("XNATIVE_RT_HOLD_PLANT");
  mb ? setenv("XNATIVE_RT_HOLD_MB", mb, 1) : unsetenv("XNATIVE_RT_HOLD_MB");
  posix_spawn_file_actions_t fa; posix_spawn_file_actions_init(&fa);
  posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", 1, 0);
  if (getenv("RAY_HELD_LOG")) posix_spawn_file_actions_addopen(&fa, 2, getenv("RAY_HELD_LOG"), O_WRONLY | O_CREAT | O_APPEND, 0644);
  if (!show) posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", 1, 0);
  pid_t p; int st = 0; fflush(stdout);
  if (posix_spawn(&p, self, &fa, NULL, (char *[]){self, num, NULL}, environ)) return 128;
  posix_spawn_file_actions_destroy(&fa);
  while (waitpid(p, &st, 0) < 0) {}
  return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
}
static void want(int rc, int is, const char *what, int k) { if (rc != is) { printf("FAILED: case %d %s: exit %d, not %d\n", k, what, rc, is); bad++; } }
int main(int argc, char **argv) {
  if (argc > 1) return memLimitRc(test_main(argc, argv));
  const char *sw = getenv("XNATIVE_RT_SCENE_HOLD");
  said_on = sw && atoi(sw) > 0;
  puts(said_on ? "With XNATIVE_RT_SCENE_HOLD=1: every scene stays on" : "As it is by default: every scene stays on");
  for (int k = 0; k <= 13; k++) { const int rc = run(argv[0], k, NULL, NULL, YES, YES); if (rc == 77) return 77; want(rc, 0, "with the switch", k); }
  want(run(argv[0], 16, NULL, NULL, YES, YES), 0, "with the switch", 16);
  want(run(argv[0], 17, NULL, NULL, YES, YES), 0, "with room", 17);
  want(run(argv[0], 18, NULL, NULL, YES, YES), 0, "a full Mac", 18);
  setenv("XNATIVE_RT_EVICT_LESS", "0", 1);
  want(run(argv[0], 17, NULL, NULL, YES, YES), 1, "with room, the old rule: must fail", 17);
  unsetenv("XNATIVE_RT_EVICT_LESS");
  want(run(argv[0], 19, NULL, NULL, YES, YES), 0, "what the title freed goes", 19);
  want(run(argv[0], 14, NULL, "1", YES, YES), 0, "at the limit", 14);
  want(run(argv[0], 15, NULL, NULL, YES, YES), 0, "cost", 15);
  puts("RT_OFF: empty triangles left out");
  setenv("XNATIVE_RT_OFF", "1", 1);
  want(run(argv[0], 21, NULL, NULL, YES, YES), 0, "empty triangles", 21);
  want(run(argv[0], 23, NULL, NULL, YES, YES), 0, "missing after the last update", 23);
  setenv("XNATIVE_RT_OFF_HEAL", "0", 1);
  want(run(argv[0], 23, NULL, NULL, YES, YES), 1, "not built once more: must fail", 23);
  unsetenv("XNATIVE_RT_OFF_HEAL");
  setenv("XNATIVE_RT_OFF", "3", 1);
  want(run(argv[0], 21, NULL, NULL, YES, YES), 1, "left out from the first build on: must fail", 21);
  unsetenv("XNATIVE_RT_OFF");
  puts("The scene table: new scenes are there at once");
  want(run(argv[0], 22, NULL, NULL, YES, YES), 0, "new scenes", 22);
  setenv("RAY_COUNT_LATE", "1", 1);
  { const int rc = run(argv[0], 22, NULL, NULL, YES, YES); printf("  the count as one copy a scene, as before: exit %d (1 as a rule; the order of the copies is the GPU's)\n", rc); }
  unsetenv("RAY_COUNT_LATE");
  want(run(argv[0], 20, NULL, NULL, YES, YES), 0, "every object is right in every frame", 20);
  puts("With XNATIVE_RT_SCENE_HOLD=0, as before: these must fail");
  static const int was_dark[] = {1, 2, 3, 5, 6, 7, 8, 9, 10, 11, 16};
  want(run(argv[0], 0, NULL, NULL, NO, YES), 0, "without the switch", 0);
  for (size_t i = 0; i < sizeof was_dark / sizeof *was_dark; i++) want(run(argv[0], was_dark[i], NULL, NULL, NO, YES), 1, "without the switch", was_dark[i]);
  puts("Planted faults: these must fail");
  want(run(argv[0], 8, "early", NULL, YES, YES), 1, "let go too early", 8);
  want(run(argv[0], 11, "early", NULL, YES, YES), 1, "let go too early", 11);
  want(run(argv[0], 13, "list", NULL, YES, YES), 1, "the list always says: not in it", 13);
  want(run(argv[0], 12, "nolist", NULL, YES, YES), 1, "without the list", 12);
  want(run(argv[0], 16, "nolist", NULL, YES, YES), 1, "without the list", 16);
  want(run(argv[0], 1, NULL, "0", YES, YES), 1, "nothing may be kept", 1);
  setenv("RAY_SCENE_OFF", "1", 1);
  want(run(argv[0], 10, NULL, NULL, YES, YES), 1, "the first of five scenes switched off", 10);
  puts(bad ? "FAILED" : "PASSED");
  return bad != 0;
}
