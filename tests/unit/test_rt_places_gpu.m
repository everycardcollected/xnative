// test_rt_places_gpu.m: XNATIVE_RT_PLACES_LOG=1 in the engine itself. The log must say "the same" when the processor wrote the object list
// before the build, and must notice it when the GPU writes the list in the same submission, just before the build.
// Needs XN_GPU_LEASE_HELD=1; at most 768 MiB.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include "mem.h"
#include "mem_limit.h"
#include "exec.h"

enum { PAGES = 32, MANY = 1500, VERTS = 2 * MEM_PAGE, INDICES = VERTS + 256, SHAPE = 4 * MEM_PAGE, SCENE = 8 * MEM_PAGE, LIST = 12 * MEM_PAGE, NEXT = 16 * MEM_PAGE, POINTERS = 20 * MEM_PAGE };
typedef struct { float row[12]; uint32_t id_mask, at_flags; uint64_t shape; } Instance;   // D3D12_RAYTRACING_INSTANCE_DESC
static Mem *mem;
static Exec *ex;
static uint64_t io;
static uint32_t fails;
static _Atomic uint32_t faults;
static Instance list[MANY];
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL line %d: %s: ", __LINE__, #c); printf(__VA_ARGS__); puts(""); } } while (0)
static void on_fault(void *u, const char *name, const char *detail) { (void)u; atomic_fetch_add(&faults, 1); fprintf(stderr, "engine: %s: %s\n", name ? name : "?", detail ? detail : ""); }
static void on_ended(void *u, uint64_t t, int failed) { (void)u; (void)t; if (failed) atomic_fetch_add(&faults, 1); }
static int limit_idle(uint64_t ns) { return execWaitIdleNoFault(ex, ns) || execIsDead(ex); }
static _Noreturn void stop(const char *what) { fprintf(stderr, "STOP: %s\n", what); if (ex) execDrain(ex); _exit(1); }
static void guest(uint64_t va, const void *p, size_t n) {
  uint64_t bad = 0;
  void *h = memHostBegin(mem, va, n, MEM_W, &bad);
  if (!h) stop("guest memory");
  memcpy(h, p, n);
  memHostEnd(mem, va, n);
}
static void submit(ExecStream *s) { memLimitCheck(); s->version = EXEC_VERSION; if (!execSubmit(ex, 0, s)) stop("a submit was refused"); execDrain(ex); }
static void fill(float cam, int cars) {   // `cars` objects have moved by themselves as well
  for (uint32_t i = 0; i < MANY; i++) {
    list[i] = (Instance){{1, 0, 0, (float)(i % 40) * 10.0f + cam, 0, 1, 0, (float)(i / 40) * 10.0f, 0, 0, 1, 0}, 0xff000000u | i, 0, io + SHAPE};
    if ((int)i < cars) list[i].row[7] += 1.0f;
  }
  list[7].id_mask &= 0xffffffu;   // one is off
}
static void build(int late, int pointers) {   // late: the GPU copies the list to its place in the same submission
  guest(io + (late ? NEXT : LIST), list, sizeof list);
  ExecCopy c = {.kind = EXEC_COPY_MEMORY, .from_va = io + NEXT, .to_va = io + LIST, .bytes = sizeof list};
  ExecBuildAS b = {.dst_va = io + SCENE, .type = EXEC_RT_TYPE_TLAS, .instances_va = io + (pointers ? POINTERS : LIST), .instance_count = MANY, .is_ptr_array = pointers};
  ExecOp op[2] = {{EXEC_OP_COPY, 0}, {EXEC_OP_BUILD_AS, 0}};
  submit(&(ExecStream){.nops = late ? 2 : 1, .ops = late ? op : op + 1, .ncopies = 1, .copies = &c, .nbuild_as = 1, .build_as = &b});
}
static long field(const char *row, const char *name) { const char *p = strstr(row, name); return p ? atol(p + strlen(name)) : -1; }

int main(void) { @autoreleasepool {
  setvbuf(stdout, NULL, _IOLBF, 0);
  if (!getenv("XN_GPU_LEASE_HELD")) { fprintf(stderr, "run it under the GPU lock\n"); return 2; }
  setenv("XNATIVE_HW_RT", "only", 1);
  setenv("XNATIVE_RT_PLACES_LOG", "1", 1);
  id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
  memLimitStart(dev, 768);
  FILE *said = tmpfile();
  const int was = dup(2);
  fflush(stderr); dup2(fileno(said), 2);
  MemErr me = MEM_OK;
  static uint32_t pages[PAGES];
  if (!(mem = memCreateWithResidency((__bridge void *)dev, &me, 0))) return MEM_LIMIT_BROKEN;
  memSetGpuFallback(mem, 1);
  if (memReserve(mem, 0, (uint64_t)PAGES * MEM_PAGE, MEM_PAGE, MEM_LO, MEM_HI, &io) != MEM_OK || memPages(mem, PAGES, 1, pages) != MEM_OK) return MEM_LIMIT_BROKEN;
  for (uint32_t i = 0; i < PAGES; i++) pages[i] = pages[0] + i;
  if (memMap(mem, io, pages, PAGES, MEM_W) != MEM_OK) return MEM_LIMIT_BROKEN;
  ExecConfig ec = {.flags = EXEC_CHECK_FATAL, .queues = 2, .view_rows = 256, .sampler_rows = 16, .ended = on_ended, .fault = on_fault};
  ExecErr ee = EXEC_OK;
  if (!(ex = execCreate((__bridge void *)dev, mem, &ec, &ee))) return MEM_LIMIT_BROKEN;
  mem_limit_idle = limit_idle;
  ExecOp op = {EXEC_OP_MAP, 0};
  ExecMap mp = {.va = io, .pages = PAGES};
  submit(&(ExecStream){.nops = 1, .ops = &op, .nmaps = 1, .maps = &mp, .npage_list = PAGES, .page_list = pages});

  const float v[9] = {0, 0, 5, 16, 0, 5, 0, 12, 5};
  const uint16_t corner[4] = {0, 1, 2, 0};
  static uint64_t at[MANY];
  for (uint32_t i = 0; i < MANY; i++) at[i] = io + LIST + i * 64ull;
  guest(io + VERTS, v, sizeof v); guest(io + INDICES, corner, sizeof corner); guest(io + POINTERS, at, sizeof at);
  ExecRtGeom g = {.vertex_va = io + VERTS, .vertex_stride = 12, .vertex_count = 3, .vertex_format = 6, .index_va = io + INDICES, .index_count = 3, .index_format = 57, .geom_flags = EXEC_RT_GEOM_OPAQUE};
  ExecBuildAS shape = {.dst_va = io + SHAPE, .type = EXEC_RT_TYPE_BLAS, .blas_builder = EXEC_RT_BUILDER_BUILD, .geom_count = 1};
  op = (ExecOp){EXEC_OP_BUILD_AS, 0};
  submit(&(ExecStream){.nops = 1, .ops = &op, .nbuild_as = 1, .build_as = &shape, .nrt_geoms = 1, .rt_geoms = &g});

  fill(0, 0); build(0, 0);      // 1
  fill(0, 0); build(0, 0);      // 2: nothing has moved
  fill(0, 60); build(0, 0);     // 3: 60 objects moved 1 m
  fill(0, 60); build(0, 1);     // 4: the same through pointers
  fill(3, 60); build(1, 0);     // 5: the GPU writes it: every object that is on differs, and the GPU's first one is at 3
  fill(3, 60); build(0, 0);     // 6: the same again, written by the processor
  static uint32_t none[PAGES];
  for (uint32_t i = 0; i < PAGES; i++) none[i] = MEM_NONE;
  op = (ExecOp){EXEC_OP_MAP, 0};
  submit(&(ExecStream){.nops = 1, .ops = &op, .nmaps = 1, .maps = &mp, .npage_list = PAGES, .page_list = none});
  mem_limit_idle = NULL;
  execDestroy(ex); ex = NULL;
  fflush(stderr); dup2(was, 2); close(was);
  rewind(said);
  char row[4096];
  int n = 0, end = 0, differs = 0;
  while (fgets(row, sizeof row, said)) {
    if (!strstr(row, "[RT_PLACES]")) { if (strstr(row, "engine:")) fputs(row, stdout); continue; }
    fputs(row, stdout);
    if (strstr(row, "end: 0 builds not logged")) end = strstr(row, " 0 still waiting") != NULL;
    if (strstr(row, "differs")) differs += strstr(row, "at 0.000") && strstr(row, "at 3.000");
    if (field(row, " nth=") < 1) continue;
    n++;
    CHECK(field(row, " nth=") == n && field(row, " n=") == MANY && field(row, " live=") == MANY - 1 && field(row, " unread=") == 0 && field(row, " unknown=") == 0, "build %d", n);
    CHECK(field(row, " diff=") == (n == 5 ? MANY - 1 : 0), "build %d: %ld objects differ", n, field(row, " diff="));
    CHECK(field(row, " follows=") == (n > 1), "build %d", n);
    if (n == 5) CHECK(field(row, " old=") == 0, "none of them is what the build before had");
    if (n == 2 || n == 4) CHECK(field(row, " still=") == MANY - 1, "build %d", n);
    if (n == 3) CHECK(field(row, " still=") == MANY - 1 - 59 && field(row, " moved=") == 59 && field(row, " new=") == 0, "build 3");
    CHECK(field(row, " ptrs=") == (n == 4), "build %d", n);
  }
  fclose(said);
  CHECK(n == 6 && end && differs == 1, "%d builds, end %d, told %d", n, end, differs);
  CHECK(!atomic_load(&faults), "the engine reported %u faults", atomic_load(&faults));
  memRelease(mem, io, (uint64_t)PAGES * MEM_PAGE);
  memFree(mem, pages[0], PAGES);
  memDestroy(mem);
  puts(fails ? "test_rt_places_gpu: FAIL" : "test_rt_places_gpu: PASS");
  return memLimitRc(fails ? 1 : 0);
} }
