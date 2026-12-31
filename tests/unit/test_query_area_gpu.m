// Visibility queries on the GPU, with counts worked out by hand from the geometry.
// Real throughout: mem, tex, exec, exec_metal and gfx as the game uses them, and the two shaders the game draws its query boxes
// with (vs 4693f4cdfdbaf314, ps bab1de6f7ff96024), which are the game's and not in the repository: argument 1 is the folder that has them.
// The answers are read from the game's kind of buffer (heap type 3, one 64-bit number each) after the queue's fence.
// test_query_area_gpu <folder> every case must give its count
// test_query_area_gpu <folder> plant planted fault: one draw of case 2a is left out; that case and no other must fail
// test_query_area_gpu <folder> alarm the alarm query_unanswered: silent for answered queries and for one still open, fires for the
// planted fault xnAlarmPlantForTest: query, which takes the address of one real answer
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <math.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "gfx.h"
#include "gfx_fssm_adapter.h"
#include "gfx_internal.h"
#include "mem_limit.h"
#include "xn_alarm.h"

#define C(o, m, ...) (o)->v->m((o), ##__VA_ARGS__)
enum { W = 1120, H = 624, SLOTS = 64, DRAWS = 512 };   // the size the game draws these boxes at in Series X mode
static const uint64_t POISON = 0xdeadbeefdeadbeefull;

static _Atomic int g_faults;
static void *g_dev;
static Tex *g_tex;
static Exec *g_exec;
static void on_fault(void *ctx, const char *name, const char *detail) { (void)ctx; g_faults++; fprintf(stderr, "  [FAULT %s] %s\n", name, detail); }
static void on_ended(void *ctx, uint64_t ticket, int failed) { (void)ctx; if (g_dev) gfxEnded(g_dev, ticket, failed); }
static uint32_t on_mapped(void *ctx, uint64_t va, const uint32_t *pages, uint32_t n, GpuConvertJob *jobs, uint32_t max) {
  (void)ctx;
  return g_tex ? texMapped(g_tex, va, pages, n, jobs, max) : 0;
}
static uint64_t on_tex_run(void *ctx, const GpuConvertJob *jobs, uint32_t n) { (void)ctx; return execConvertSync(g_exec, jobs, n); }
static void on_alarm(int sig) {
  (void)sig;
  static const char m[] = "[FAIL] test_query_area_gpu took too long\n";
  (void)!write(2, m, sizeof m - 1);
  _exit(2);
}
static void die(const char *fmt, ...) __attribute__((noreturn, format(printf, 1, 2)));
static void die(const char *fmt, ...) {
  va_list ap; va_start(ap, fmt); fprintf(stderr, "[FATAL] "); vfprintf(stderr, fmt, ap); fputc('\n', stderr); va_end(ap);
  exit(memLimitRc(1));
}
#define OK(x) do { HRESULT hr_ = (x); if (hr_ != S_OK) die("%s: 0x%x", #x, (unsigned)hr_); } while (0)

typedef struct { float lo[3], hi[3]; } Box;   // x and y in pixels from the lower left corner, z the distance; perspective: see cam()
typedef struct {
  Mem *mem; ID3D12Device2 *dev; ID3D12CommandQueue *q; ID3D12Fence *fence; uint64_t at;
  ID3D12GraphicsCommandList6 *cl; ID3D12CommandAllocator *al[4]; uint32_t nal;
  ID3D12DescriptorHeap *views, *rtvs, *dsvs;
  ID3D12RootSignature *rs;
  ID3D12PipelineState *box[4], *wall;   // box: by CullMode 1 none, 2 front, 3 back; depth test on, depth write off. wall: writes depth
  ID3D12Resource *rt, *rt2, *ds, *vb, *ib, *cb, *out;
  void *heap;
  uint64_t out_va, cb_va;
  uint32_t draws;
  int queried_draws;   // counts the draws of the box pipelines, for the planted fault
} Env;
static int g_plant, g_leave_out = -1;
static int g_pass, g_fail, g_gap;

static void put(Env *e, uint64_t va, const void *src, size_t n) {
  uint64_t bad = 0;
  void *p = memHostBegin(e->mem, va, n, MEM_W, &bad);
  if (!p) die("write %zu bytes at 0x%llx", n, (unsigned long long)va);
  memcpy(p, src, n); memHostEnd(e->mem, va, n);
}
static uint64_t answer(Env *e, uint32_t i) {
  uint64_t v = 0, bad = 0;
  if (!memHostRead(e->mem, e->out_va + 8ull * i, &v, 8, &bad)) die("read answer %u", i);
  return v;
}
static ID3D12Resource *buffer_(Env *e, uint32_t heap, uint64_t bytes) {
  D3D12_HEAP_PROPERTIES hp = {.Type = heap};
  D3D12_RESOURCE_DESC d = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = bytes, .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc = {1, 0}, .Layout = 1};
  ID3D12Resource *r = NULL;
  OK(C(e->dev, CreateCommittedResource, &hp, 0, &d, 0, NULL, &IID_ID3D12Resource, (void **)&r));
  return r;
}
static ID3D12Resource *target(Env *e, uint32_t format, uint32_t flags) {
  D3D12_HEAP_PROPERTIES hp = {.Type = D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC d = {.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = W, .Height = H, .DepthOrArraySize = 1, .MipLevels = 1, .Format = format, .SampleDesc = {1, 0}, .Flags = flags};
  ID3D12Resource *r = NULL;
  OK(C(e->dev, CreateCommittedResource, &hp, 0, &d, flags & 2 ? D3D12_RESOURCE_STATE_DEPTH_WRITE : D3D12_RESOURCE_STATE_RENDER_TARGET, NULL, &IID_ID3D12Resource, (void **)&r));
  return r;
}
static D3D12_CPU_DESCRIPTOR_HANDLE cpu_at(Env *e, ID3D12DescriptorHeap *h, uint32_t i) {
  D3D12_CPU_DESCRIPTOR_HANDLE r; D3D12_DESCRIPTOR_HEAP_DESC d;
  C(h, GetCPUDescriptorHandleForHeapStart, &r); C(h, GetDesc, &d);
  r.ptr += (uint64_t)i * C(e->dev, GetDescriptorHandleIncrementSize, d.Type);
  return r;
}
static NSData *shader(const char *dir, const char *name) {
  NSData *d = [NSData dataWithContentsOfFile:[NSString stringWithFormat:@"%s/%s", dir, name]];
  if (!d.length) die("NOT RUN: %s/%s is missing", dir, name);
  return d;
}

// drawing
static void begin(Env *e) {
  ID3D12CommandAllocator *a = e->al[e->nal++ % 4];
  OK(C(a, Reset));
  OK(C(e->cl, Reset, a, NULL));
}
static void aim(Env *e, ID3D12Resource *rt, uint32_t w, uint32_t h) {
  D3D12_CPU_DESCRIPTOR_HANDLE r = cpu_at(e, e->rtvs, rt == e->rt2), z = cpu_at(e, e->dsvs, 0);
  D3D12_VIEWPORT vp = {0, 0, (float)w, (float)h, 0, 1};
  D3D12_RECT sc = {0, 0, (int)w, (int)h};
  ID3D12DescriptorHeap *hs[] = {e->views};
  C(e->cl, SetDescriptorHeaps, 1, (void *)hs);
  C(e->cl, OMSetRenderTargets, 1, &r, 0, &z);
  C(e->cl, RSSetViewports, 1, &vp);
  C(e->cl, RSSetScissorRects, 1, &sc);
  C(e->cl, SetGraphicsRootSignature, e->rs);
  C(e->cl, IASetPrimitiveTopology, 4);
  D3D12_VERTEX_BUFFER_VIEW v = {C(e->vb, GetGPUVirtualAddress), 8 * 12, 12};
  D3D12_INDEX_BUFFER_VIEW i = {C(e->ib, GetGPUVirtualAddress), 72, 57 /* R16_UINT */};
  C(e->cl, IASetVertexBuffers, 0, 1, &v);
  C(e->cl, IASetIndexBuffer, &i);
}
static void clear(Env *e) { C(e->cl, ClearDepthStencilView, cpu_at(e, e->dsvs, 0), 1, 0.0f, 0, 0, NULL); }   // 0 is far: the game's depth runs from 1 down
// near 0: straight view, pixels as they are, distance 0..1. near > 0: a camera at the origin looking along z, `near` pixels wide per unit at distance 1.
static void draw(Env *e, ID3D12PipelineState *p, Box b, float near, float k, uint32_t w, uint32_t h) {
  if (e->draws >= DRAWS) die("too many draws");
  if (p != e->wall && e->queried_draws++ == g_leave_out) return;   // planted fault
  float c0[16] = {0}, c1[128] = {0}, *m = c1 + 0x160 / 4;   // the shader: pos * columns c0[0..2] + c0[3], then the matrix at 0x160
  for (int a = 0; a < 3; a++) { c0[a * 4 + a] = (b.hi[a] - b.lo[a]) / 2; c0[12 + a] = (b.hi[a] + b.lo[a]) / 2; }
  if (near == 0) {
    m[0] = 2.0f / (float)w; m[5] = 2.0f / (float)h; m[10] = -1; m[12] = -1; m[13] = -1; m[14] = 1; m[15] = 1;
  } else { m[0] = 2 * k / (float)w; m[5] = 2 * k / (float)h; m[11] = 1; m[14] = near; }   // depth = near / z, clipped where z < near
  const uint32_t n = e->draws++;
  put(e, e->cb_va + 1024ull * n, c0, 64);
  put(e, e->cb_va + 1024ull * n + 512, c1, 512);
  D3D12_GPU_DESCRIPTOR_HANDLE g;
  C(e->views, GetGPUDescriptorHandleForHeapStart, &g);
  g.ptr += 2ull * n * C(e->dev, GetDescriptorHandleIncrementSize, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  C(e->cl, SetPipelineState, p);
  C(e->cl, SetGraphicsRootDescriptorTable, 0, g);
  C(e->cl, DrawIndexedInstanced, 36, 1, 0, 0, 0);
}
static void box(Env *e, int cull, Box b) { draw(e, e->box[cull], b, 0, 0, W, H); }
static void wall(Env *e, Box b) { draw(e, e->wall, b, 0, 0, W, H); }
static void Q(Env *e, uint32_t i) { C(e->cl, BeginQuery, e->heap, 0, i); }
static void E(Env *e, uint32_t i) { C(e->cl, EndQuery, e->heap, 0, i); }
static void resolve(Env *e, uint32_t type, uint32_t first, uint32_t n, uint32_t to) { C(e->cl, ResolveQueryData, e->heap, type, first, n, e->out, 8ull * to); }
static void go(Env *e) {
  OK(C(e->cl, Close));
  void *l[] = {e->cl};
  C(e->q, ExecuteCommandLists, 1, l);
  OK(C(e->q, Signal, e->fence, ++e->at));
}
static void wait_(Env *e) {
  while (C(e->fence, GetCompletedValue) < e->at) usleep(200);
  e->draws = 0;
}
static void poison(Env *e) { for (uint32_t i = 0; i < SLOTS; i++) put(e, e->out_va + 8ull * i, &POISON, 8); }
static void want(Env *e, const char *what, uint32_t at, uint64_t expected) {
  const uint64_t got = answer(e, at);
  const int ok = got == expected;
  *(ok ? &g_pass : &g_fail) += 1;
  if (got == POISON && expected != POISON) printf("  [FAIL] %s: expected %llu, nothing was written\n", what, (unsigned long long)expected);
  else printf("  [%s] %s: expected %llu, got %llu\n", ok ? "ok" : "FAIL", what, (unsigned long long)expected, (unsigned long long)got);
}
// A place where the code is known to differ from the console and says so in its counter. Neither right nor a surprise.
static void gap(Env *e, const char *what, uint32_t at, uint64_t right, uint64_t known, uint64_t bad_more) {
  const uint64_t got = answer(e, at);
  if (got == known && bad_more == 1) { g_gap++; printf("  [KNOWN GAP] %s: the console gives %llu, ours %llu, counted as bad once\n", what, (unsigned long long)right, (unsigned long long)got); }
  else { g_fail++; printf("  [FAIL] %s: the console gives %llu, the known gap %llu with 1 more bad, got %llu with %llu more\n", what, (unsigned long long)right, (unsigned long long)known, (unsigned long long)got, (unsigned long long)bad_more); }
}
static uint64_t bad(void) { return atomic_load(&((GfxDevice *)g_dev)->query_bad); }

// The box 200 x 100 pixels large: 20,000 for each face that is seen.
static const Box A = {{300, 200, .5f}, {500, 300, .6f}};
static void cases(Env *e) {
  const Box left = {{200, 100, .1f}, {400, 400, .2f}}, all = {{200, 100, .1f}, {600, 400, .2f}}, behind = {{200, 100, .8f}, {600, 400, .9f}},
            between = {{200, 100, .54f}, {600, 400, .56f}}, small = {{700, 50, .3f}, {731, 67, .4f}};   // small: 31 x 17 = 527
  printf("1. a box of 200 x 100 pixels: nothing in front, half covered, covered\n");
  poison(e); begin(e); aim(e, e->rt, W, H); clear(e);
  Q(e, 0); box(e, 3, A); E(e, 0);
  Q(e, 1); box(e, 1, A); E(e, 1);
  Q(e, 2); box(e, 2, A); E(e, 2);
  clear(e); wall(e, left); Q(e, 3); box(e, 3, A); E(e, 3);
  clear(e); wall(e, all); Q(e, 4); box(e, 3, A); E(e, 4);
  clear(e); wall(e, behind); Q(e, 5); box(e, 3, A); E(e, 5);
  clear(e); wall(e, between); Q(e, 6); box(e, 3, A); E(e, 6); Q(e, 7); box(e, 2, A); E(e, 7); Q(e, 8); box(e, 1, A); E(e, 8);
  resolve(e, 0, 0, 9, 0); go(e); wait_(e);
  want(e, "1a free, back faces culled", 0, 20000);
  want(e, "1b free, no culling (front and back face, neither writes depth)", 1, 40000);
  want(e, "1c free, front faces culled", 2, 20000);
  want(e, "1d a wall in front of the left half", 3, 10000);
  want(e, "1e a wall in front of all of it", 4, 0);
  want(e, "1f a wall behind it", 5, 20000);
  want(e, "1g a wall between its faces, back faces culled", 6, 20000);
  want(e, "1h a wall between its faces, front faces culled", 7, 0);
  want(e, "1i a wall between its faces, no culling", 8, 20000);

  printf("2. two draws in one query, one query over two passes, whether there is anything\n");
  poison(e); begin(e); aim(e, e->rt, W, H); clear(e);
  if (g_plant) g_leave_out = e->queried_draws + 1;
  Q(e, 0); box(e, 3, A); box(e, 3, small); E(e, 0);
  g_leave_out = -1;
  Q(e, 1); box(e, 3, A); aim(e, e->rt2, W, H); box(e, 3, small); E(e, 1);
  Q(e, 2); box(e, 3, small);
  C(e->cl, CopyBufferRegion, e->out, 8 * 60, e->cb, 0, 8);   // work between the passes that no pass can hold
  aim(e, e->rt, W, H); box(e, 3, A); E(e, 2);
  Q(e, 3); box(e, 3, A); E(e, 3);
  clear(e); wall(e, all); Q(e, 4); box(e, 3, A); E(e, 4);
  resolve(e, 0, 0, 3, 0); resolve(e, 1, 3, 2, 3); go(e); wait_(e);
  want(e, "2a two boxes in one query", 0, 20527);
  want(e, "2b one query over two passes with other targets", 1, 20527);
  want(e, "2c one query over two passes with a copy between", 2, 20527);
  want(e, "2d binary, seen", 3, 1);
  want(e, "2e binary, covered", 4, 0);

  printf("3. what a slot held before\n");
  poison(e); begin(e); aim(e, e->rt, W, H); clear(e);
  Q(e, 10); box(e, 3, A); E(e, 10); resolve(e, 0, 10, 1, 0);
  Q(e, 10); E(e, 10); resolve(e, 0, 10, 1, 1);
  Q(e, 11); box(e, 3, A); E(e, 11);   // never asked for
  Q(e, 12); box(e, 3, A); E(e, 12);   // never asked for
  Q(e, 13); box(e, 3, A); E(e, 13); resolve(e, 0, 13, 1, 4); resolve(e, 0, 13, 1, 5);
  go(e); wait_(e);
  begin(e); aim(e, e->rt, W, H); clear(e);
  Q(e, 11); E(e, 11);
  Q(e, 12); box(e, 3, small); E(e, 12);
  resolve(e, 0, 11, 2, 2); go(e); wait_(e);
  want(e, "3a the first use of the slot", 0, 20000);
  want(e, "3b no draws, after an old number that was asked for", 1, 0);
  want(e, "3c no draws, after an old number that nobody asked for", 2, 0);
  want(e, "3d a small box, after an old number that nobody asked for", 3, 527);
  want(e, "3e asked for once", 4, 20000);
  want(e, "3f the same query asked for a second time", 5, 20000);

  printf("4. a query around others\n");
  const uint64_t b0 = bad();
  poison(e); begin(e); aim(e, e->rt, W, H); clear(e);
  Q(e, 20); for (uint32_t i = 21; i < 24; i++) { Q(e, i); box(e, 3, i == 22 ? small : A); E(e, i); } E(e, 20);
  Q(e, 30); box(e, 3, small); Q(e, 31); box(e, 3, A); E(e, 31); Q(e, 32); E(e, 32); E(e, 30);
  resolve(e, 0, 20, 4, 0); resolve(e, 0, 30, 3, 4); go(e); wait_(e);
  want(e, "4a around 20000, 527 and 20000", 0, 40527);
  want(e, "4b the first inside", 1, 20000);
  want(e, "4c the second inside", 2, 527);
  want(e, "4d the third inside", 3, 20000);
  want(e, "4e around a draw of its own (527), then 20000 and an empty one", 4, 20527);
  want(e, "4f the one inside it", 5, 20000);
  want(e, "4g the empty one inside it", 6, 0);
  if (bad() != b0) { g_fail++; printf("  [FAIL] 4a to 4g were counted as bad %llu times, expected 0\n", (unsigned long long)(bad() - b0)); }
  const uint64_t b1 = bad();
  poison(e); begin(e); aim(e, e->rt, W, H); clear(e);
  Q(e, 20); Q(e, 21); box(e, 3, A); E(e, 21); box(e, 3, small); E(e, 20);
  resolve(e, 0, 20, 2, 0); go(e); wait_(e);
  gap(e, "4h a draw of its own after one inside has ended", 0, 20527, 20000, bad() - b1);
  want(e, "4i the one inside", 1, 20000);

  printf("9. where a query starts from zero\n");
  poison(e); begin(e); aim(e, e->rt, W, H); clear(e);
  for (uint32_t i = 50; i < 56; i++) { Q(e, i); box(e, 3, A); E(e, i); }   // old numbers in all of them, never asked for
  go(e); wait_(e);
  begin(e); aim(e, e->rt, W, H); clear(e);
  Q(e, 50); aim(e, e->rt2, W, H); box(e, 3, small); E(e, 50);   // its first draw is in the next pass
  Q(e, 53); box(e, 3, small); E(e, 53); Q(e, 52); box(e, 3, A); E(e, 52); Q(e, 53); box(e, 3, A); box(e, 3, small); E(e, 53);   // backwards, and 53 again
  Q(e, 54); box(e, 3, small); E(e, 54); Q(e, 52); box(e, 3, small); E(e, 52);
  resolve(e, 0, 50, 1, 0); resolve(e, 0, 52, 3, 1); resolve(e, 0, 51, 1, 4); go(e); wait_(e);
  want(e, "9a the first draw in a later pass than the start", 0, 527);
  want(e, "9b a slot used a second time, after one with a higher number", 1, 527);
  want(e, "9c a slot used a second time, right behind the one before it", 2, 20527);
  want(e, "9d the slot after it", 3, 527);
  want(e, "9e a slot that no new query touched keeps its number", 4, 20000);
  poison(e); begin(e); aim(e, e->rt, W, H); clear(e);
  Q(e, 55); box(e, 3, A); E(e, 55); resolve(e, 0, 55, 1, 0);
  Q(e, 55); box(e, 3, small); E(e, 55); resolve(e, 0, 55, 1, 1); resolve(e, 0, 55, 1, 2);
  Q(e, 55); E(e, 55); resolve(e, 1, 55, 1, 3); go(e); wait_(e);
  want(e, "9f read, before a new query in the same slot", 0, 20000);
  want(e, "9g read again, after the new query", 1, 527);
  want(e, "9h and once more", 2, 527);
  want(e, "9i whether there is anything, after a third query without draws", 3, 0);
  begin(e); resolve(e, 0, 20, 2, 4); go(e); wait_(e);   // of 4h, in a list of its own
  want(e, "9j an inner answer read again in a later list", 5, 20000);

  printf("6. the same box in a picture of half the size: counted in pixels drawn, not scaled\n");
  const Box half = {{150, 100, .5f}, {250, 150, .6f}};
  poison(e); begin(e); aim(e, e->rt, W / 2, H / 2); clear(e);
  Q(e, 0); draw(e, e->box[3], half, 0, 0, W / 2, H / 2); E(e, 0);
  resolve(e, 0, 0, 1, 0); go(e); wait_(e);
  want(e, "6a 100 x 50", 0, 5000);

  printf("7. the camera in the box, and a box cut by the near plane (perspective)\n");
  // k 400: at distance z a width of x is x * 400 / z pixels. Near plane at 1. The cut box runs from 0.5 to 4 and is 0.5 to each side:
  // at the near plane that is 400 x 200 pixels, and every ray through them leaves the box once, by a face seen from its inside.
  const Box around = {{-3, -3, -3}, {3, 3, 3}}, cut = {{-.5f, -.25f, .5f}, {.5f, .25f, 4}}, ahead = {{-.5f, -.25f, 2}, {.5f, .25f, 4}};
  poison(e); begin(e); aim(e, e->rt, W, H); clear(e);
  for (uint32_t i = 0; i < 3; i++) {
    Q(e, i); draw(e, e->box[i + 1], around, 1, 400, W, H); E(e, i);
    Q(e, 3 + i); draw(e, e->box[i + 1], cut, 1, 400, W, H); E(e, 3 + i);
    Q(e, 6 + i); draw(e, e->box[i + 1], ahead, 1, 400, W, H); E(e, 6 + i);
  }
  resolve(e, 0, 0, 9, 0); go(e); wait_(e);
  want(e, "7a camera inside, no culling", 0, W * H);
  want(e, "7b camera inside, front faces culled", 1, W * H);
  want(e, "7c camera inside, back faces culled", 2, 0);
  want(e, "7d cut by the near plane, no culling", 3, 80000);
  want(e, "7e cut by the near plane, front faces culled", 4, 80000);
  want(e, "7f cut by the near plane, back faces culled", 5, 0);
  want(e, "7g wholly ahead, no culling (200 x 100, twice)", 6, 40000);
  want(e, "7h wholly ahead, front faces culled", 7, 20000);
  want(e, "7i wholly ahead, back faces culled", 8, 20000);

  printf("8. four lists in flight at a time that use the same slots, 25 rounds\n");
  uint32_t wrong = 0; uint64_t got = 0, exp = 0;
  for (uint32_t r = 0; r < 25; r++) {
    poison(e);
    for (uint32_t k = 0; k < 4; k++) {
      begin(e); aim(e, e->rt, W, H); clear(e);
      for (uint32_t i = 0; i < 4; i++) { Q(e, 40 + i); box(e, 3, (Box){{100, 100, .5f}, {100 + 10.f * (float)(1 + i + 4 * k), 110, .6f}}); E(e, 40 + i); }
      resolve(e, 0, 40, 4, 4 * k); go(e);
    }
    wait_(e);
    for (uint32_t i = 0; i < 16; i++) if (answer(e, i) != 100ull * (i + 1)) { if (!wrong++) { got = answer(e, i); exp = 100ull * (i + 1); } }
  }
  *(wrong ? &g_fail : &g_pass) += 1;
  printf("  [%s] 8a 400 answers, %u wrong", wrong ? "FAIL" : "ok", wrong);
  if (wrong) printf(", first expected %llu, got %llu", (unsigned long long)exp, (unsigned long long)got);
  printf("\n");
}

static void alarm_says(const char *what, uint64_t of, uint64_t bad_, int64_t open) {
  XnAlarmState s;
  xnAlarmGet(XN_ALARM_QUERY_UNANSWERED, &s);
  const int ok = s.of == of && s.bad == bad_ && s.open == open;
  *(ok ? &g_pass : &g_fail) += 1;
  printf("  [%s] %s: %llu of %llu, %lld open (expected %llu of %llu, %lld open)%s%s\n", ok ? "ok" : "FAIL", what, (unsigned long long)s.bad, (unsigned long long)s.of,
         (long long)s.open, (unsigned long long)bad_, (unsigned long long)of, (long long)open, s.nkinds ? ": " : "", s.nkinds ? s.kinds[0].kind : "");
}
static void one(Env *e) {
  poison(e); begin(e); aim(e, e->rt, W, H); clear(e);
  Q(e, 0); box(e, 3, A); E(e, 0); Q(e, 1); E(e, 1);
  resolve(e, 0, 0, 2, 0);
}
static void alarms(Env *e) {
  xnAlarmResetForTest(); xnAlarmPlantForTest(NULL, 0);
  one(e); go(e); wait_(e);
  want(e, "answered", 0, 20000);
  alarm_says("two answered queries, one of them empty", 2, 0, 0);
  one(e);   // recorded, not sent: what the end of a run looks like
  alarm_says("two more that are still open", 4, 0, 2);
  go(e); wait_(e);
  alarm_says("the same two, sent and answered", 4, 0, 0);
  xnAlarmFrame(1, 1); xnAlarmPlantForTest("query", 1);
  one(e); go(e); wait_(e);
  want(e, "planted: nothing written", 0, POISON);
  alarm_says("planted: two never answered", 6, 2, 0);
  xnAlarmPlantForTest(NULL, 0);
  begin(e); C(e->cl, ResolveQueryData, e->heap, 0, 0, 1, NULL, 0ull); C(e->cl, Close);
  alarm_says("one asked for without a destination", 7, 3, 0);
  xnAlarmsPrint(stdout);
}

static int run(int argc, char **argv) {
  @autoreleasepool {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc < 2) die("NOT RUN: argument 1 is the folder with 4693f4cdfdbaf314.g.bin and bab1de6f7ff96024.p.bin");
    g_plant = argc > 2 && !strcmp(argv[2], "plant");
    setenv("XNATIVE_NO_STAGE_CACHE", "1", 1);   // nothing of this goes into a cache of the game
    NSData *vs = shader(argv[1], "4693f4cdfdbaf314.g.bin"), *ps = shader(argv[1], "bab1de6f7ff96024.p.bin");
    signal(SIGALRM, on_alarm); alarm(60);
    Env env = {0}, *e = &env;
    id<MTLDevice> mtl = MTLCreateSystemDefaultDevice();
    if (![mtl supportsFamily:MTLGPUFamilyMetal4]) die("Metal 4 required");
    memLimitStart(mtl, 3072);
    MemErr me; ExecErr ee;
    if (!(e->mem = memCreate((__bridge void *)mtl, &me))) die("memCreate: %s", memText(me));
    if (!(g_tex = texCreate(e->mem))) die("texCreate");
    ExecConfig ec = {.flags = EXEC_CHECK_FATAL, .queues = 3, .view_rows = 4096, .sampler_rows = 8, .ended = on_ended, .fault = on_fault, .mapped = on_mapped};
    if (!(g_exec = execCreate((__bridge void *)mtl, e->mem, &ec, &ee))) die("execCreate: %d", ee);
    texSetRun(g_tex, on_tex_run, g_exec);
    texSetWaitTicket(g_tex, (void (*)(void *, uint64_t))execWaitTicket, g_exec);
    execKernels(g_exec, texKernelSource());
    static GfxFssmAdapterCtx fssm;
    GfxConfig gc = {.reflect = gfxFssmReflectAdapter, .fault = on_fault, .ctx = &fssm, .queues = 3, .view_rows = 4096, .sampler_rows = 8, .timestamp_hz = 1000000000ull, .lazy_pso = 1};
    OK(gfxCreateDevice(e->mem, g_tex, g_exec, &gc, &IID_ID3D12Device2, (void **)&e->dev));
    g_dev = e->dev;
    D3D12_COMMAND_QUEUE_DESC qd = {.Type = D3D12_COMMAND_LIST_TYPE_DIRECT};
    OK(C(e->dev, CreateCommandQueue, &qd, &IID_ID3D12CommandQueue, (void **)&e->q));
    OK(C(e->dev, CreateFence, 0, 0, &IID_ID3D12Fence, (void **)&e->fence));
    for (int i = 0; i < 4; i++) OK(C(e->dev, CreateCommandAllocator, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, (void **)&e->al[i]));
    OK(C(e->dev, CreateCommandList, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, e->al[0], NULL, &IID_ID3D12GraphicsCommandList6, (void **)&e->cl));
    OK(C(e->cl, Close));
    D3D12_DESCRIPTOR_HEAP_DESC vh = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, DRAWS * 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0}, rh = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2, 0, 0}, dh = {D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, 0, 0};
    OK(C(e->dev, CreateDescriptorHeap, &vh, &IID_ID3D12DescriptorHeap, (void **)&e->views));
    OK(C(e->dev, CreateDescriptorHeap, &rh, &IID_ID3D12DescriptorHeap, (void **)&e->rtvs));
    OK(C(e->dev, CreateDescriptorHeap, &dh, &IID_ID3D12DescriptorHeap, (void **)&e->dsvs));

    e->rt = target(e, 28, 1); e->rt2 = target(e, 28, 1); e->ds = target(e, 20 /* the game's: D32_FLOAT_S8X24_UINT */, 2);
    C(e->dev, CreateRenderTargetView, e->rt, NULL, cpu_at(e, e->rtvs, 0));
    C(e->dev, CreateRenderTargetView, e->rt2, NULL, cpu_at(e, e->rtvs, 1));
    C(e->dev, CreateDepthStencilView, e->ds, NULL, cpu_at(e, e->dsvs, 0));
    e->vb = buffer_(e, 2, 65536); e->ib = buffer_(e, 2, 65536); e->cb = buffer_(e, 2, 1024 * DRAWS); e->out = buffer_(e, 3 /* READBACK, the game's */, 65536);
    e->out_va = C(e->out, GetGPUVirtualAddress); e->cb_va = C(e->cb, GetGPUVirtualAddress);
    for (uint32_t i = 0; i < DRAWS; i++) for (uint32_t k = 0; k < 2; k++) {
      D3D12_CONSTANT_BUFFER_VIEW_DESC d = {e->cb_va + 1024ull * i + 512ull * k, k ? 512 : 256};
      C(e->dev, CreateConstantBufferView, &d, cpu_at(e, e->views, 2 * i + k));
    }
    // Corner c: bit 0 x, bit 1 y, bit 2 z. Each face runs clockwise as seen from outside, with x to the right, y up and z away: there
    // (v1 - v0) x (v2 - v0) points outwards. Clockwise is D3D12's front face when FrontCounterClockwise is 0.
    float v[8][3]; uint16_t ix[36]; uint32_t n = 0;
    for (int c = 0; c < 8; c++) for (int a = 0; a < 3; a++) v[c][a] = c >> a & 1 ? 1 : -1;
    for (int a = 0; a < 3; a++) for (int s = 0; s < 2; s++) {
      const int b = (a + 1) % 3, c = (a + 2) % 3, o = s << a;
      int f[4] = {o, o | 1 << b, o | 1 << b | 1 << c, o | 1 << c};   // b then c: its product points along +a
      if (!s) { const int t = f[1]; f[1] = f[3]; f[3] = t; }
      const int t[6] = {0, 1, 2, 0, 2, 3};
      for (int i = 0; i < 6; i++) ix[n++] = (uint16_t)f[t[i]];
    }
    put(e, C(e->vb, GetGPUVirtualAddress), v, sizeof v); put(e, C(e->ib, GetGPUVirtualAddress), ix, sizeof ix);

    D3D12_DESCRIPTOR_RANGE range = {D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 2, 0, 0, 0};
    D3D12_ROOT_PARAMETER par = {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE};
    par.DescriptorTable.NumDescriptorRanges = 1; par.DescriptorTable.pDescriptorRanges = &range;
    D3D12_ROOT_SIGNATURE_DESC rd = {1, &par, 0, NULL, 1};
    void *blob = NULL; size_t bytes = 0;
    OK(gfxSerializeRootSignature(&rd, &blob, &bytes));
    OK(C(e->dev, CreateRootSignature, 0, blob, bytes, &IID_ID3D12RootSignature, (void **)&e->rs));
    free(blob);
    D3D12_INPUT_ELEMENT_DESC el = {"POSITION", 0, 6 /* R32G32B32_FLOAT */, 0, 0, 0, 0};
    for (uint32_t i = 0; i < 4; i++) {   // 0 is the wall
      D3D12_GRAPHICS_PIPELINE_STATE_DESC d = {0};
      d.pRootSignature = e->rs;
      d.VS = (D3D12_SHADER_BYTECODE){vs.bytes, vs.length}; d.PS = (D3D12_SHADER_BYTECODE){ps.bytes, ps.length};
      d.SampleMask = ~0u; d.SampleDesc.Count = 1;
      d.RasterizerState = (D3D12_RASTERIZER_DESC){.FillMode = 3, .CullMode = i ? i : 1, .DepthClipEnable = 1};
      d.DepthStencilState.DepthEnable = 1; d.DepthStencilState.DepthWriteMask = !i; d.DepthStencilState.DepthFunc = 7;   // greater or equal, as the game's
      d.InputLayout = (D3D12_INPUT_LAYOUT_DESC){&el, 1};
      d.PrimitiveTopologyType = 3; d.NumRenderTargets = 1; d.RTVFormats[0] = 28; d.DSVFormat = 20;   // colour writes nothing, as in the game
      OK(C(e->dev, CreateGraphicsPipelineState, &d, &IID_ID3D12PipelineState, (void **)(i ? &e->box[i] : &e->wall)));
    }
    const uint32_t qh[3] = {0, 2460, 0};   // the game's heap
    OK(C(e->dev, CreateQueryHeap, (void *)qh, &IID_IUnknown, &e->heap));

    if (argc > 2 && !strcmp(argv[2], "alarm")) alarms(e); else cases(e);
    gfxQueryReport(e->dev, "end of the test");
    execDrain(g_exec);
    printf("=== %d right, %d wrong, %d known gap, %d faults%s ===\n", g_pass, g_fail, g_gap, g_faults, g_plant ? " (planted: a draw left out of 2a)" : "");
    printf("5. several samples per pixel: not tested, no pipeline of the game has more than one\n");
    fflush(stdout);
    if (argc > 2 && !strcmp(argv[2], "alarm")) g_faults = 0;   // the last case asks for a refusal
    _exit(memLimitRc(g_plant ? !(g_fail == 1) : g_fail || g_faults));   // the driver takes the rest back
  }
}
int main(int argc, char **argv) { return memLimitRc(run(argc, argv)); }
