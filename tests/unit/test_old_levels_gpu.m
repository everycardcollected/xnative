// The texture store by hand (tex_store.c) with real contents. The GPU draws, clears or copies into ONE level (and slice) of a texture.
// All its other levels and slices get new bytes in guest memory: every second one from the CPU, the others from a copy command by address,
// both announced. Then guest memory is read, which writes the texture back, and after it the texture itself. Every level must have its
// newest bytes in both. Runs under xn_lock.py gpu; argument: only the cases whose name contains it.
//
// barrier_for_all: a barrier to UNORDERED_ACCESS for all subresources does not say which level the shaders will write, so the whole
// texture counts as written. What the game writes behind it by address has to win all the same. gfxWholeMarks(0) counts such
// barriers; with XNATIVE_MEMGATE=1 the [UNDRAWN] lines print it as "barriers=".
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "gfx.h"
#include "gfx_internal.h"
#include "mem_limit.h"
#include "exec_dev.h"
#include "xn_ra.h"

#define C(o, m, ...) (o)->v->m((o), ##__VA_ARGS__)
#define DIE(...) do { fprintf(stderr, "[FATAL] " __VA_ARGS__); fputc('\n', stderr); exit(memLimitRc(2)); } while (0)
enum { W = 256, H = 256, LEVELS = 9, SLICES = 2, SUBS = LEVELS * SLICES, PAGES = 64, UP = 8 << 20 };

static Mem *mem; static Tex *tex; static Exec *ex; static ID3D12Device2 *dev; static ID3D12CommandQueue *q; static ID3D12CommandAllocator *alloc;
static ID3D12GraphicsCommandList6 *cl, *cl2; static ID3D12CommandAllocator *alloc2; static ID3D12DescriptorHeap *rtvs; static ID3D12Resource *up; static uint64_t up_va, tex_va; static GfxPso pso;
static _Atomic int faults;

static void on_fault(void *c, const char *name, const char *detail) { (void)c; atomic_fetch_add(&faults, 1); fprintf(stderr, "  [FAULT %s] %s\n", name, detail); }
static void on_ended(void *c, uint64_t ticket, int failed) { (void)c; if (dev) gfxEnded(dev, ticket, failed); }
static uint32_t on_mapped(void *c, uint64_t va, const uint32_t *pages, uint32_t n, GpuConvertJob *jobs, uint32_t max) { (void)c; return tex ? texMapped(tex, va, pages, n, jobs, max) : 0; }
static uint64_t on_run(void *c, const GpuConvertJob *jobs, uint32_t n) { (void)c; return execConvertSync(ex, jobs, n); }
static void on_alarm(int s) { (void)s; static const char m[] = "[FAIL] test_old_levels_gpu hangs\n"; (void)write(2, m, sizeof m - 1); _exit(2); }
static int limit_idle(uint64_t ns) { return execWaitIdleNoFault(ex, ns) || execIsDead(ex); }
static void put(uint64_t va, const void *p, size_t n) { uint64_t bad; void *h = memHostBegin(mem, va, n, MEM_W, &bad); if (!h) DIE("write at %llx", (unsigned long long)va); memcpy(h, p, n); memHostEnd(mem, va, n); }
static void get(uint64_t va, void *p, size_t n) { uint64_t bad; void *h = memHostBegin(mem, va, n, MEM_R, &bad); if (!h) DIE("read at %llx", (unsigned long long)va); memcpy(p, h, n); memHostEnd(mem, va, n); }
static void begin(void) { execDrain(ex); C(alloc, Reset); if (C(cl, Reset, alloc, NULL) != S_OK) DIE("list reset"); }
static void run(void) { if (C(cl, Close) != S_OK) DIE("list close"); void *l[1] = {cl}; memLimitCheck(); C(q, ExecuteCommandLists, 1, l); }
static uint32_t mip(uint32_t v, uint32_t m) { return v >> m ? v >> m : 1; }
static uint32_t mix(uint32_t x) { x ^= x >> 16; x *= 0x7feb352du; x ^= x >> 15; x *= 0x846ca68bu; return x ^ x >> 16; }
// The two top bits of every byte say who wrote it: 1 what was there first, 2 the copy into the level, 3 the new bytes.
static uint32_t word(uint32_t who, uint64_t at) { return (mix((uint32_t)at + who) & 0x3f3f3f3fu) | who * 0x40404040u; }

typedef enum { DRAW, CLEAR, COPY, BARRIER } Op;
// The last five: the copy by address stands in front of the GPU's write in one list; it goes into a piece of the very level that the GPU writes
// (behind it, in one list behind it, in one list in front of it); and the next list of the same call reads the copied bytes by address.
typedef enum { LATER, SAME_LIST, BEFORE, FIRST, PIECE, PIECE_SAME_LIST, PIECE_FIRST, NEXT_LIST, WHENS } When;
static const char *const op_name[] = {"draw", "clear", "copy", "barrier_for_all"}, *const when_name[] = {"bytes_later", "bytes_in_the_same_list", "bytes_before",
  "bytes_first_in_the_same_list", "a_piece_of_it_later", "a_piece_of_it_in_the_same_list", "a_piece_of_it_first_in_the_same_list", "read_by_the_next_list"};
typedef struct { TexDesc td; TexLayout l; uint32_t *who; } Map;   // who: subresource + 1 of each word of the memory
static uint64_t texel(const Map *m, uint32_t s, uint32_t x, uint32_t y) { return texTexel(&m->td, &m->l, 0, s, x, y, 0) / 4; }

static void gpu_op(Op op, ID3D12Resource *t, uint32_t level, uint32_t slice, const Map *m, uint32_t *want) {
  const uint32_t w = mip(W, level), h = mip(H, level), s = level + slice * LEVELS;
  D3D12_CPU_DESCRIPTOR_HANDLE rtv;
  C(rtvs, GetCPUDescriptorHandleForHeapStart, &rtv);
  const D3D12_RENDER_TARGET_VIEW_DESC rd = {DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RTV_DIMENSION_TEXTURE2DARRAY, .Texture2DArray = {level, slice, 1, 0}};
  if (op == DRAW || op == CLEAR) C(dev, CreateRenderTargetView, t, &rd, rtv);
  if (op == CLEAR) { const float c[4] = {0x11 / 255.0f, 0x22 / 255.0f, 0x33 / 255.0f, 0x44 / 255.0f}; C(cl, ClearRenderTargetView, rtv, c, 0, NULL); }
  if (op == DRAW) {
    const D3D12_VIEWPORT vp = {0, 0, (float)w, (float)h, 0, 1};
    const D3D12_RECT sc = {0, 0, (int)w, (int)h};
    C(cl, OMSetRenderTargets, 1, &rtv, 0, NULL);
    C(cl, RSSetViewports, 1, &vp); C(cl, RSSetScissorRects, 1, &sc); C(cl, IASetPrimitiveTopology, 4);
    C(cl, SetPipelineState, (ID3D12PipelineState *)&pso);
    C(cl, DrawInstanced, 3, 1, 0, 0);
  }
  if (op == COPY) {
    const uint32_t pitch = (w * 4 + 255) & ~255u;
    uint8_t *src = calloc(pitch, h);
    for (uint32_t y = 0; y < h; y++) for (uint32_t x = 0; x < w; x++) { const uint32_t v = word(2, texel(m, s, x, y)); memcpy(src + (size_t)y * pitch + x * 4, &v, 4); }
    put(up_va + UP / 2, src, (size_t)pitch * h);
    free(src);
    const D3D12_TEXTURE_COPY_LOCATION to = {.pResource = t, .Type = 0, .SubresourceIndex = s}, from = {.pResource = up, .Type = 1, .PlacedFootprint = {UP / 2, {DXGI_FORMAT_R8G8B8A8_UNORM, w, h, 1, pitch}}};
    C(cl, CopyTextureRegion, &to, 0, 0, 0, &from, NULL);
  }
  if (op == BARRIER) {
    D3D12_RESOURCE_BARRIER b = {0};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = (void *)t; b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET; b.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    b.Transition.Subresource = D3D12_REQ_SUBRESOURCE_ALL;
    C(cl, ResourceBarrier, 1, &b);
    return;
  }
  for (uint32_t y = 0; y < h; y++) for (uint32_t x = 0; x < w; x++)
    want[texel(m, s, x, y)] = op == CLEAR ? 0x44332211u : op == COPY ? word(2, texel(m, s, x, y)) : ((x & 255) | (y & 255) << 8 | 0x5au << 16 | 0xb4u << 24);
}
// New bytes for all subresources but `but`. by: 1 the CPU's half, 2 the half that a list copies by address. The source lies in `up` at the same offsets.
static void new_bytes(const Map *m, uint32_t but, int by, uint32_t *want) {
  const uint32_t n = (uint32_t)(m->l.bytes / 4);
  for (uint32_t i = 0; i < n;) {
    const uint32_t s = m->who[i];
    uint32_t k = i + 1;
    while (k < n && m->who[k] == s && k % 16384) k++;
    if (s && s - 1 != but && (by & (s % 2 ? 1 : 2))) {
      for (uint32_t j = i; j < k; j++) want[j] = word(3, j);
      if (s % 2) put(tex_va + i * 4ull, want + i, (k - i) * 4ull); else gfxCopyMemory(cl, tex_va + i * 4ull, up_va + i * 4ull, (k - i) * 4ull);
    }
    i = k;
  }
}
// A copy by address into some texels of subresource s, not even a whole row of blocks.
static void piece(const Map *m, uint32_t s, uint32_t *want) {
  const uint32_t all = mip(W, s % LEVELS) * mip(H, s % LEVELS), lo = all / 7 + 1, hi = lo + all / 5 + 1;
  for (uint32_t i = 0, c = 0; i < m->l.bytes / 4; i++) if (m->who[i] == s + 1 && ++c > lo && c <= hi) {
    uint32_t k = i;
    do { want[k] = word(3, k); k++; } while (k < m->l.bytes / 4 && k % 16384 && m->who[k] == s + 1 && ++c <= hi);
    gfxCopyMemory(cl, tex_va + i * 4ull, up_va + i * 4ull, (k - i) * 4ull);
    i = k - 1;
  }
}
static int judge(const char *what, const Map *m, const uint32_t *got, const uint32_t *want, uint32_t drawn) {
  uint32_t bad[SUBS] = {0}, old[SUBS] = {0}, all = 0;
  for (uint32_t i = 0; i < m->l.bytes / 4; i++) if (m->who[i] && got[i] != want[i]) { all++; bad[m->who[i] - 1]++; old[m->who[i] - 1] += got[i] == word(1, i); }
  if (!all) return 0;
  printf("  %s: %u texels wrong:", what, all);
  for (uint32_t s = 0; s < SUBS; s++) if (bad[s]) printf(" level %u slice %u%s %u (%u the old bytes, %u of the copy)", s % LEVELS, s / LEVELS, s == drawn ? " (the GPU's)" : s % 2 ? " (by address)" : " (CPU)", bad[s], old[s], bad[s] - old[s]);
  printf("\n");
  return 1;
}
static int one(Op op, When when, uint32_t level, uint32_t slice) {
  const D3D12_RESOURCE_DESC rd = {.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = W, .Height = H, .DepthOrArraySize = SLICES, .MipLevels = LEVELS, .Format = DXGI_FORMAT_R8G8B8A8_UNORM,
                                  .SampleDesc = {1, 0}, .Layout = 0x100 | 9, .Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
  ID3D12Resource *t = NULL;
  Map m = {0};
  execDrain(ex);
  if (gfxCreatePlacedResourceAtVa(dev, tex_va, &rd, 0, NULL, &IID_ID3D12Resource, (void **)&t) != S_OK || !t) DIE("the texture");
  m.td = ((GfxResource *)t)->td;
  if (texLayout(&m.td, &m.l, NULL) != TEX_OK || m.l.bytes > PAGES * MEM_PAGE || m.l.bytes > UP / 4) DIE("layout");
  const size_t bytes = m.l.bytes;
  m.who = calloc(bytes / 4, 4);
  for (uint32_t s = 0; s < SUBS; s++) for (uint32_t y = 0; y < mip(H, s % LEVELS); y++) for (uint32_t x = 0; x < mip(W, s % LEVELS); x++) m.who[texel(&m, s, x, y)] = s + 1;
  uint32_t *want = malloc(bytes), *got = malloc(bytes), *data = malloc(bytes);
  for (uint32_t i = 0; i < bytes / 4; i++) want[i] = word(1, i), data[i] = word(3, i);
  put(tex_va, want, bytes);
  put(up_va, data, bytes);
  // The texture takes the first bytes, all levels: it is read once.
  const D3D12_BOX dot = {0, 0, 0, 1, 1, 1};
  begin();
  for (uint32_t s = 0; s < SUBS; s++) {
    const D3D12_TEXTURE_COPY_LOCATION to = {.pResource = up, .Type = 1, .PlacedFootprint = {UP - 65536, {DXGI_FORMAT_R8G8B8A8_UNORM, 1, 1, 1, 256}}}, from = {.pResource = t, .Type = 0, .SubresourceIndex = s};
    C(cl, CopyTextureRegion, &to, 0, 0, 0, &from, &dot);
  }
  run(); execDrain(ex);

  const uint32_t sub = op == BARRIER ? SUBS : level + slice * LEVELS;
  if (when == BEFORE) { begin(); new_bytes(&m, sub, 2, want); run(); execDrain(ex); new_bytes(&m, sub, 1, want); }
  begin();
  if (when == FIRST) new_bytes(&m, sub, 2, want);
  if (when == PIECE_FIRST) piece(&m, sub, want);
  gpu_op(op, t, level, slice, &m, want);
  if (when == SAME_LIST) new_bytes(&m, sub, 2, want);
  if (when == PIECE_SAME_LIST) piece(&m, sub, want);
  run(); execDrain(ex);
  if (when == SAME_LIST || when == FIRST) new_bytes(&m, sub, 1, want);
  if (when == PIECE) { begin(); piece(&m, sub, want); run(); execDrain(ex); }
  int bad = 0;
  if (when == NEXT_LIST) {
    begin(); C(alloc2, Reset);
    if (C(cl2, Reset, alloc2, NULL) != S_OK) DIE("list reset");
    new_bytes(&m, sub, 2, want);
    gfxCopyMemory(cl2, up_va + UP / 4, tex_va, bytes);
    if (C(cl, Close) != S_OK || C(cl2, Close) != S_OK) DIE("list close");
    void *two[2] = {cl, cl2};
    memLimitCheck();
    C(q, ExecuteCommandLists, 2, two); execDrain(ex);
    get(up_va + UP / 4, got, bytes);
    bad = judge("what the next list read", &m, got, want, sub);
  }
  if (when == LATER) { begin(); new_bytes(&m, sub, 2, want); run(); execDrain(ex); new_bytes(&m, sub, 1, want); }

  get(tex_va, got, bytes);
  bad |= judge("guest memory", &m, got, want, sub);
  begin();
  uint32_t at[SUBS], end = 0;
  for (uint32_t s = 0; s < SUBS; s++) {
    const uint32_t w = mip(W, s % LEVELS), h = mip(H, s % LEVELS), pitch = (w * 4 + 255) & ~255u;
    const D3D12_TEXTURE_COPY_LOCATION to = {.pResource = up, .Type = 1, .PlacedFootprint = {at[s] = end, {DXGI_FORMAT_R8G8B8A8_UNORM, w, h, 1, pitch}}}, from = {.pResource = t, .Type = 0, .SubresourceIndex = s};
    C(cl, CopyTextureRegion, &to, 0, 0, 0, &from, NULL);
    end = (end + pitch * h + 65535) & ~65535u;
  }
  run(); execDrain(ex);
  uint8_t *flat = malloc(end);
  get(up_va, flat, end);
  for (uint32_t s = 0; s < SUBS; s++) for (uint32_t y = 0; y < mip(H, s % LEVELS); y++) for (uint32_t x = 0; x < mip(W, s % LEVELS); x++)
    memcpy(&got[texel(&m, s, x, y)], flat + at[s] + (size_t)y * ((mip(W, s % LEVELS) * 4 + 255) & ~255u) + x * 4, 4);
  bad |= judge("the texture", &m, got, want, sub);
  C(t, Release);
  execDrain(ex);
  free(flat); free(want); free(got); free(data); free(m.who);
  return bad;
}
static void no_destroy(GfxObj *o) { (void)o; }
static NSData *lib(const char *dir, const char *name) { NSData *l = [NSData dataWithContentsOfFile:[NSString stringWithFormat:@"%s/%s.metallib", dir, name]]; if (!l.length) DIE("no %s.metallib", name); return l; }

static int test_main(int argc, char **argv) { @autoreleasepool {
  setvbuf(stdout, NULL, _IOLBF, 0);
  const char *lease = getenv("XN_GPU_LEASE_HELD");
  if (!lease || strcmp(lease, "1")) DIE("run it under xn_lock.py gpu");
  signal(SIGALRM, on_alarm); alarm(60);
  id<MTLDevice> mtl = MTLCreateSystemDefaultDevice();
  memLimitStart(mtl, 3072);
  MemErr me; ExecErr ee; char why[160] = "";
  if (!(mem = memCreate((__bridge void *)mtl, &me))) DIE("memCreate: %s", memText(me));
  if (!(tex = texCreate(mem))) DIE("texCreate");
  const ExecConfig ec = {.flags = EXEC_CHECK_FATAL, .queues = 3, .view_rows = 256, .sampler_rows = 8, .ended = on_ended, .fault = on_fault, .mapped = on_mapped};
  if (!(ex = execCreate((__bridge void *)mtl, mem, &ec, &ee))) DIE("execCreate: %d", ee);
  mem_limit_idle = limit_idle;
  texSetRun(tex, on_run, ex);
  texSetWaitTicket(tex, (void (*)(void *, uint64_t))execWaitTicket, ex);
  execKernels(ex, texKernelSource());
  const GfxConfig gc = {.fault = on_fault, .queues = 3, .view_rows = 256, .sampler_rows = 8, .timestamp_hz = 1000000000ull, .lazy_pso = 1};
  if (gfxCreateDevice(mem, tex, ex, &gc, &IID_ID3D12Device2, (void **)&dev) != S_OK) DIE("gfxCreateDevice");
  const D3D12_COMMAND_QUEUE_DESC qd = {.Type = D3D12_COMMAND_LIST_TYPE_DIRECT};
  const D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 4, 0, 0};
  const D3D12_HEAP_PROPERTIES hp = {.Type = D3D12_HEAP_TYPE_UPLOAD};
  const D3D12_RESOURCE_DESC bd = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = UP, .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc = {1, 0}, .Layout = 1};
  if (C(dev, CreateCommandQueue, &qd, &IID_ID3D12CommandQueue, (void **)&q) != S_OK || C(dev, CreateCommandAllocator, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, (void **)&alloc) != S_OK ||
      C(dev, CreateCommandList, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, NULL, &IID_ID3D12GraphicsCommandList6, (void **)&cl) != S_OK || C(cl, Close) != S_OK ||
      C(dev, CreateCommandAllocator, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, (void **)&alloc2) != S_OK ||
      C(dev, CreateCommandList, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc2, NULL, &IID_ID3D12GraphicsCommandList6, (void **)&cl2) != S_OK || C(cl2, Close) != S_OK ||
      C(dev, CreateDescriptorHeap, &hd, &IID_ID3D12DescriptorHeap, (void **)&rtvs) != S_OK || C(dev, CreateCommittedResource, &hp, 0, &bd, 0xAC3, NULL, &IID_ID3D12Resource, (void **)&up) != S_OK) DIE("d3d objects");
  up_va = C(up, GetGPUVirtualAddress);
  uint32_t phys, pages[PAGES];
  if (memReserve(mem, 0, PAGES * MEM_PAGE, MEM_PAGE, MEM_LO, MEM_HI, &tex_va) != MEM_OK || memPages(mem, PAGES, 1, &phys) != MEM_OK) DIE("memory");
  for (uint32_t i = 0; i < PAGES; i++) pages[i] = phys + i;
  ExecMap map = {.va = tex_va, .first_page = 0, .pages = PAGES};
  if (memMap(mem, tex_va, pages, PAGES, MEM_R | MEM_W) != MEM_OK || gfxQueueMapPages(q, &map, 1, pages, PAGES, NULL, NULL) != S_OK) DIE("map");
  execDrain(ex);
  // A pipeline of our own Metal shaders, in the shape the lists take: no root signature, one RGBA8 target, triangles.
  const char *dir = [[@(argv[0]) stringByDeletingLastPathComponent] fileSystemRepresentation];
  NSData *vs = lib(dir, "old_levels_vs"), *ps = lib(dir, "old_levels_ps");
  const ExecPipelineDesc pd = {.geometry_lib = vs.bytes, .geometry_bytes = vs.length, .pixel_lib = ps.bytes, .pixel_bytes = ps.length, .targets = 1, .format = {MTLPixelFormatRGBA8Unorm}, .samples = 1, .write_mask = {15}};
  static const int no_vt;
  gfxObjInit(&pso.o, (GfxDevice *)dev, K_PSO, &no_vt, no_destroy);
  if (!(pso.h = execPipeline(ex, &pd, why))) DIE("pipeline: %s", why);
  pso.topo = 3; pso.nrt = 1; pso.rtv[0] = DXGI_FORMAT_R8G8B8A8_UNORM; pso.samples = 1; pso.rast.CullMode = 1; pso.rast.FillMode = 3; pso.rast.DepthClipEnable = 1;

  int failed = 0, ran = 0;
  for (Op op = DRAW; op <= BARRIER; op++) for (uint32_t where = 0; where < 3; where++) for (When when = LATER; when < WHENS; when++) {
    if (op == BARRIER && (where || when > BEFORE)) continue;
    const uint32_t level = where == 1 ? 5 : 0, slice = where == 2;
    char name[120];
    snprintf(name, sizeof name, "%s_into_level_%u_slice_%u_%s", op_name[op], level, slice, when_name[when]);
    if (argc > 1 && !strstr(name, argv[1])) continue;
    const int f0 = atomic_load(&faults), bad = one(op, when, level, slice) || atomic_load(&faults) != f0;
    printf("[%s] %s\n", bad ? "FAIL" : "PASS", name);
    ran++, failed += bad;
  }
  printf("%s: %d of %d cases failed, %d faults\n", failed || !ran ? "FAILED" : "ALL RIGHT", failed, ran, atomic_load(&faults));
  memLimitReport();
  execDrain(ex);
  return failed || !ran || atomic_load(&faults) ? 1 : 0;   // the process ends here: nothing is under way
} }
int main(int argc, char **argv) { return memLimitRc(test_main(argc, argv)); }
