// Conservative rasterisation (the pipeline flag ConservativeRaster) on the GPU.
// Real throughout: mem, tex, exec, exec_metal and gfx as the game uses them, and the game's own light tile shaders (vertex: point
// 22ad00fbec72610f, capsule 0e727ddfdbcfc164, quad 9314802c78764135, spot 6a04618bb8ec05d8; pixel c6e7c24c4979fc23). They are the game's
// and not in the repository: argument 1 is the folder that has them.
// test_conservative_gpu <folder> [today | mesh] [miss | extra | off]
// test_conservative_gpu <folder> time <lights> <flag> <percent behind the camera> GPU time of many car lights (car_light_time.inc)
// test_conservative_gpu <folder> rule [<folder for the pictures>] car lights all over a large picture, each pixel against the rule (car_light_time.inc)
// (nothing) the right rule: with the flag every pixel that a shape touches, without it every pixel whose centre it covers
// today the flag is ignored: every case must follow the rule of the centre; where that is wrong it counts as a known gap
// mesh the right rule, but the mesh shaders (groups B and M) are expected to ignore the flag, as today
// miss planted: a scissor hides one tile of case C1 from the GPU. C1 with the flag and no other must fail
// extra planted: case C1 draws a second shape somewhere else. C1 with the flag and no other must fail
// off planted: case L2 is drawn with a pipeline made without the flag. That case and no other must fail (says nothing with today)
//
// Groups: C controls, L light tiles, B cables (mesh shaders), S W T D single triangles, M shadow depth (mesh shaders, depth target only), N through the camera's plane,
// K kinds of draws, Z without area, A distant car lights (colour target), F fog volumes. [OPEN] marks what the console does in a way that isn't public: those
// values are printed and count as neither right nor wrong.
//
// The game's setting for the light tiles: 35 x 20 pixels, one for each tile of 64 x 64, no colour and no depth target, front faces culled. The pixel shader sets
// the light's bit in the tile's words with an atomic or, and those words are what is read back here.
//
// The pixel shader tests the light against the tile once more. So that this can't hide a wrong tile, it is given another light than the
// vertex shader: the shaders read two records. The vertex shader's record (proxy) has the shape under test. The pixel shader's
// record says: a capsule at the camera with a radius of 32768, while no tile is further away than about 200. The tile's depths are 200 nearest and
// 100 farthest: that keeps the light's depth range (0 to 100) inside, and leaves out two outputs that are not looked at here.
// Case C0 checks this: a shape over the whole picture must set all 700 tiles.
//
// What is expected comes from the shape's corners as whole numbers (homogeneous, before the division by w) and from nothing that was drawn.
// "Touches" is decided by cutting the triangle with the four sides of the pixel's square, in whole numbers.
// Free zone: a pixel counts as neither right nor wrong if that answer changes when the square grows or shrinks by 1/128 of a pixel on
// each side. That is 1/256 for the uncertainty D3D allows in tiers 2 and 3 and 1/256 for corners rounded to 1/256. (Tier 1 allows 1/2)
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "gfx.h"
#include "gfx_fssm_adapter.h"
#include "gfx_internal.h"
#include "mem_limit.h"

#define C(o, m, ...) (o)->v->m((o), ##__VA_ARGS__)
enum { TX = 35, TY = 20, TILE = 64, WORDS = 13, LIGHTS = 64, PROXY = 144, RECORD = 208, FREE_256 = 2 };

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
  static const char m[] = "[FAIL] test_conservative_gpu took too long\n";
  (void)!write(2, m, sizeof m - 1);
  _exit(2);
}
static void die(const char *fmt, ...) __attribute__((noreturn, format(printf, 1, 2)));
static void die(const char *fmt, ...) {
  va_list ap; va_start(ap, fmt); fprintf(stderr, "[FATAL] "); vfprintf(stderr, fmt, ap); fputc('\n', stderr); va_end(ap);
  exit(memLimitRc(1));
}
#define OK(x) do { HRESULT hr_ = (x); if (hr_ != S_OK) die("%s: 0x%x", #x, (unsigned)hr_); } while (0)

static int g_today, g_mesh_today, g_miss, g_extra, g_off;
static int g_pass, g_fail, g_gap;

// the border cases: pixels so close to a border that either result counts as right
// Written down here so that the list can't grow unnoticed: the test fails if a case has another number than this, or isn't here.
// "on" and "off" are the flag. For cables the number is over all shifts, for car lights over both triangles.
static const struct { const char *id; int n; } BORDER[] = {
  {"L1 on", 1}, {"L5 on", 20}, {"L8 on", 2}, {"L13 off", 1}, {"T1 off", 1}, {"T1 on", 2}, {"D1 on", 14}, {"D2 off", 1},
  {"D2 on", 1}, {"D3 on", 23}, {"D4 on", 12}, {"D5 on", 1}, {"B1 off", 13}, {"B1 on", 10}, {"B2 off", 8}, {"B2 on", 6},
  {"B3 off", 10}, {"B3 on", 7}, {"B4 off", 12}, {"B4 on", 10}, {"B5 on", 1}, {"B6 off", 17}, {"B6 on", 12}, {"B7 off", 13},
  {"B7 on", 10}, {"B8 off", 8}, {"B8 on", 7}, {"M4 off", 1}, {"M4 on", 2}, {"M5 on", 14}, {"M6 off", 1}, {"M8 off", 1},
  {"M8 on", 2}, {"M9 on", 14}, {"N1 on", 1}, {"N2 off", 1}, {"N2 on", 1}, {"N3 on", 4}, {"N4 on", 2}, {"K1 on", 1},
  {"K2 on", 1}, {"K3 on", 1}, {"K4 on", 1}, {"A3 on", 3}, {"A4 on", 10}, {"A5 on", 10}, {"A6 on", 10}, {"F3 off", 4},
  {"F4 off", 2},
  {NULL, 0}};
static struct { char id[16]; int n; } g_border[256];
static int g_borders;
static void border(const char *id, int flag, int n) {
  if (!n) return;
  if (g_borders == 256) { fprintf(stderr, "[FATAL] too many border cases\n"); exit(1); }
  snprintf(g_border[g_borders].id, sizeof g_border[0].id, "%s %s", id, flag ? "on" : "off"); g_border[g_borders++].n = n;
}
static int borders_differ(void) {
  int sum = 0, bad = 0, written = 0, wsum = 0;
  printf("Border cases, where either result counts as right (free pixels):");
  for (int i = 0; i < g_borders; i++) { sum += g_border[i].n; printf("%s %s: %d", i ? "," : "", g_border[i].id, g_border[i].n); }
  while (BORDER[written].id) wsum += BORDER[written++].n;
  printf("\n%d border cases with %d free pixels; written in the test: %d with %d\n", g_borders, sum, written, wsum);
  for (int i = 0; i < g_borders || i < written; i++) {
    const int same = i < g_borders && i < written && !strcmp(g_border[i].id, BORDER[i].id) && g_border[i].n == BORDER[i].n;
    if (!same && !bad++) printf("  [FAIL] the list of border cases differs from the one written in the test, first at %s\n", i < g_borders ? g_border[i].id : BORDER[i].id);
  }
  return bad;
}

// what is right: whole numbers only
typedef __int128 I;
typedef struct { I x, y, z, w; } P;   // x/w and y/w in tiles, y down; z >= 0 is in front of the near plane
static I iabs(I a) { return a < 0 ? -a : a; }
static I gcd(I a, I b) { a = iabs(a); b = iabs(b); while (b) { const I t = a % b; a = b; b = t; } return a; }
static P less(P p) {
  const I g = gcd(gcd(p.x, p.y), gcd(p.z, p.w));
  if (g > 1) { p.x /= g; p.y /= g; p.z /= g; p.w /= g; }
  const I lim = (I)1 << 62;
  if (iabs(p.x) > lim || iabs(p.y) > lim || iabs(p.z) > lim || iabs(p.w) > lim) die("the exact numbers grew too large: change the case");
  return p;
}
typedef struct { int64_t x, y, z, w; } Side;   // inside: x*X + y*Y + z*Z + w*W >= 0
static I side(Side s, P p) { return s.x * p.x + s.y * p.y + s.z * p.z + s.w * p.w; }
static int cut(P *v, int n, Side s) {
  P out[16]; int m = 0;
  for (int i = 0; i < n; i++) {
    const P a = v[i], b = v[(i + 1) % n];
    const I da = side(s, a), db = side(s, b);
    if (da >= 0) out[m++] = a;
    if ((da > 0 && db < 0) || (da < 0 && db > 0)) {
      const I p = iabs(db), q = iabs(da);
      out[m++] = less((P){a.x * p + b.x * q, a.y * p + b.y * q, a.z * p + b.z * q, a.w * p + b.w * q});
    }
  }
  memcpy(v, out, sizeof(P) * (size_t)m);
  return m;
}
// Does the visible part of the triangle meet the square [x0, x1] x [y0, y1], given in 1/256 of a tile?
static int meets(const P *t, int64_t x0, int64_t y0, int64_t x1, int64_t y1) {
  P v[16] = {t[0], t[1], t[2]};
  const Side s[5] = {{0, 0, 1, 0}, {256, 0, 0, -x0}, {-256, 0, 0, x1}, {0, 256, 0, -y0}, {0, -256, 0, y1}};
  int n = 3;
  for (int i = 0; i < 5 && n; i++) n = cut(v, n, s[i]);
  return n > 0;
}
// Twice the area with its sign, times the w: above 0 for clockwise as seen (y runs down), which is D3D12's front face.
static I turn(const P *t) {
  return t[0].x * (t[1].y * t[2].w - t[2].y * t[1].w) - t[0].y * (t[1].x * t[2].w - t[2].x * t[1].w) + t[0].w * (t[1].x * t[2].y - t[2].x * t[1].y);
}
typedef enum { NONE, FREE, MUST } Want;
typedef struct { Want t[TY][TX]; } Map;
static void expect(Map *m, const P *tri, int ntri, int cull, int conservative) {
  for (int i = 0; i < ntri; i++) {
    const P *t = tri + 3 * i;
    const I s = turn(t);
    if (!s) continue;   // seen edge on. Whether the console draws it isn't known; the shapes here cover the same pixels without it
    if ((cull == 2 && s > 0) || (cull == 3 && s < 0)) continue;
    for (int y = 0; y < TY; y++) for (int x = 0; x < TX; x++) {
      const int64_t X = 256 * x, Y = 256 * y, f = FREE_256;
      Want w;
      if (conservative) w = meets(t, X + f, Y + f, X + 256 - f, Y + 256 - f) ? MUST : meets(t, X - f, Y - f, X + 256 + f, Y + 256 + f) ? FREE : NONE;
      else {
        const int64_t a = X + 128 - f, b = X + 128 + f, c = Y + 128 - f, d = Y + 128 + f;
        w = !meets(t, a, c, b, d) ? NONE : meets(t, a, c, a, c) && meets(t, b, c, b, c) && meets(t, a, d, a, d) && meets(t, b, d, b, d) ? MUST : FREE;
      }
      if (w > m->t[y][x]) m->t[y][x] = w;
    }
  }
}

// the shapes
enum { POINT, CAPSULE, QUAD, SPOT, KINDS };
static const char *const KIND[KINDS] = {"point", "capsule", "quad", "spot"};
static const char *const BLOB[KINDS] = {"22ad00fbec72610f.g.bin", "0e727ddfdbcfc164.g.bin", "9314802c78764135.g.bin", "6a04618bb8ec05d8.g.bin"};
// The corners as the vertex shaders number them; along the light's direction, up, across. The spot shader has a ninth one, its tip.
static const int CORNER[8][3] = {{1, -1, 1}, {1, 1, 1}, {-1, 1, 1}, {-1, -1, 1}, {1, -1, -1}, {1, 1, -1}, {-1, 1, -1}, {-1, -1, -1}};
static int g_box[36], g_spot[42];
static void build_indices(void) {
  int n = 0, m = 0;
  for (int a = 0; a < 3; a++) for (int s = 0; s < 2; s++) {
    // As in test_query_area_gpu: each face runs clockwise as seen from outside, with x to the right, y up and z away.
    static const int guest[8] = {7, 4, 6, 5, 3, 0, 2, 1};   // bit 0 x, bit 1 y, bit 2 z
    const int b = (a + 1) % 3, c = (a + 2) % 3, o = s << a;
    int f[4] = {o, o | 1 << b, o | 1 << b | 1 << c, o | 1 << c};
    if (!s) { const int t = f[1]; f[1] = f[3]; f[3] = t; }
    for (int i = 0; i < 4; i++) f[i] = guest[f[i]];
    const int q[6] = {f[0], f[1], f[2], f[0], f[2], f[3]};
    for (int i = 0; i < 6; i++) g_box[n++] = q[i];
    if (a == 0 && !s) for (int i = 0; i < 4; i++) { g_spot[m++] = 8; g_spot[m++] = f[i]; g_spot[m++] = f[(i + 1) % 4]; }
    else for (int i = 0; i < 6; i++) g_spot[m++] = q[i];
  }
}
// All lengths in 1/64. The camera is at 0 and looks along z, x to the right, y up; a tile is z / 20 wide at the distance z.
enum { UNIT = 64, ZOOM = 20, NEAR = 8 };
typedef struct {
  int kind; int64_t at[3], r;
  int64_t a[3], b[3];   // the light's direction and its second axis: unit vectors along x, y or z
  int64_t extra;        // capsule: half its length. spot: distance of the cone's base as a fraction of r, in 1/64
  int64_t wide;         // spot: half width at the end as a fraction of r, in 1/64
} Light;
static int light_tris(const Light *l, P *out) {
  // The same sums as the vertex shaders do: c = a x b, up = c x a.
  const int64_t *a = l->a, *b = l->b;
  const int64_t c[3] = {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
  const int64_t up[3] = {c[1] * a[2] - c[2] * a[1], c[2] * a[0] - c[0] * a[2], c[0] * a[1] - c[1] * a[0]};
  P corner[9];
  for (int i = 0; i < 9; i++) {
    int64_t u, v = 0, w = 0;   // in 1/64 of a 1/64
    if (i == 8) u = 0;
    else {
      u = CORNER[i][0] * l->r * UNIT; v = CORNER[i][1] * l->r * UNIT; w = CORNER[i][2] * l->r * UNIT;
      if (l->kind == QUAD) u = u > 0 ? u : 0;
      else if (l->kind == CAPSULE) u += CORNER[i][0] * l->extra * UNIT;
      else if (l->kind == SPOT) { u = CORNER[i][0] > 0 ? l->r * UNIT : l->r * l->extra; v = CORNER[i][1] * l->r * l->wide; w = CORNER[i][2] * l->r * l->wide; }
    }
    int64_t p[3] = {u, v, w};
    if (l->kind != POINT) for (int k = 0; k < 3; k++) p[k] = a[k] * u + up[k] * v + c[k] * w;
    for (int k = 0; k < 3; k++) p[k] += l->at[k] * UNIT;
    corner[i] = (P){TX * p[2] + 2 * ZOOM * p[0], TY * p[2] - 2 * ZOOM * p[1], p[2] - NEAR * UNIT, 2 * p[2]};
  }
  const int *ix = l->kind == SPOT ? g_spot : g_box, n = l->kind == SPOT ? 42 : 36;
  for (int i = 0; i < n; i++) out[i] = corner[ix[i]];
  return n / 3;
}
typedef struct { int64_t x[3], y[3]; } Tri;   // in 1/256 of a pixel
static void tri_points(const Tri *t, P *out) { for (int i = 0; i < 3; i++) out[i] = (P){t->x[i], t->y[i], 1, 256}; }

// the device
typedef struct {
  Mem *mem; ID3D12Device2 *dev; ID3D12CommandQueue *q; ID3D12Fence *fence; uint64_t at;
  ID3D12GraphicsCommandList6 *cl; ID3D12CommandAllocator *al;
  ID3D12DescriptorHeap *views, *rtvs;
  ID3D12RootSignature *rs;
  ID3D12PipelineState *pso[KINDS][2][4];   // kind of light, flag, CullMode
  NSData *vs[KINDS], *ps, *ms[2];
  ID3D12RootSignature *mesh_rs;
  ID3D12PipelineState *mesh[2][2];   // MS_VS_CascadeShadows_draw, _drawskinned; flag
  ID3D12DescriptorHeap *dsvs;
  NSData *fog_vs;
  ID3D12PipelineState *fog[2];
  ID3D12Resource *fog_boxes;
  NSData *cable_ms[2];
  ID3D12RootSignature *cable_rs;
  ID3D12PipelineState *cable[2][2];   // main picture, local shadows; flag
  ID3D12Resource *cable_points, *cable_cb;
  NSData *car_vs, *car_ps;
  ID3D12PipelineState *car[2];
  ID3D12Resource *light_rt, *light_ds, *car_cb;
  ID3D12Resource *shadow, *meshlets, *points, *world_cb, *bones, *args;
  void *sig_draw, *sig_indexed;
  ID3D12Resource *depths, *seen, *ib, *proxies, *records, *ones, *exposure, *tiles_cb, *camera_cb, *view_cb, *zeros, *list, *cluster, *out;
} Env;
static void put(Env *e, ID3D12Resource *r, uint64_t at, const void *src, size_t n) {
  uint64_t bad = 0; const uint64_t va = C(r, GetGPUVirtualAddress) + at;
  void *p = memHostBegin(e->mem, va, n, MEM_W, &bad);
  if (!p) die("write %zu bytes at 0x%llx", n, (unsigned long long)va);
  memcpy(p, src, n); memHostEnd(e->mem, va, n);
}
static ID3D12Resource *buffer_(Env *e, uint32_t heap, uint64_t bytes, uint32_t flags) {
  D3D12_HEAP_PROPERTIES hp = {.Type = heap};
  D3D12_RESOURCE_DESC d = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = bytes, .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc = {1, 0}, .Layout = 1, .Flags = flags};
  ID3D12Resource *r = NULL;
  OK(C(e->dev, CreateCommittedResource, &hp, 0, &d, 0, NULL, &IID_ID3D12Resource, (void **)&r));
  return r;
}
static ID3D12Resource *texture(Env *e, uint32_t format, uint32_t flags, uint32_t state) {
  D3D12_HEAP_PROPERTIES hp = {.Type = D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC d = {.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = TX, .Height = TY, .DepthOrArraySize = 1, .MipLevels = 1, .Format = format, .SampleDesc = {1, 0}, .Flags = flags};
  ID3D12Resource *r = NULL;
  OK(C(e->dev, CreateCommittedResource, &hp, 0, &d, state, NULL, &IID_ID3D12Resource, (void **)&r));
  return r;
}
static D3D12_CPU_DESCRIPTOR_HANDLE cpu_at(Env *e, ID3D12DescriptorHeap *h, uint32_t i) {
  D3D12_CPU_DESCRIPTOR_HANDLE r; D3D12_DESCRIPTOR_HEAP_DESC d;
  C(h, GetCPUDescriptorHandleForHeapStart, &r); C(h, GetDesc, &d);
  r.ptr += (uint64_t)i * C(e->dev, GetDescriptorHandleIncrementSize, d.Type);
  return r;
}
static ID3D12PipelineState *pipeline(Env *e, int kind, int flag, int cull) {
  ID3D12PipelineState **p = &e->pso[kind][flag][cull];
  if (!*p) {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d = {0};
    d.pRootSignature = e->rs;
    d.VS = (D3D12_SHADER_BYTECODE){e->vs[kind].bytes, e->vs[kind].length}; d.PS = (D3D12_SHADER_BYTECODE){e->ps.bytes, e->ps.length};
    d.SampleMask = ~0u; d.SampleDesc.Count = 1;
    d.RasterizerState = (D3D12_RASTERIZER_DESC){.FillMode = 3, .CullMode = (uint32_t)cull, .DepthClipEnable = 1, .ConservativeRaster = (uint32_t)flag};
    d.DepthStencilState.DepthEnable = 1; d.DepthStencilState.DepthFunc = 7;   // as the game's: a test, but no depth target
    d.PrimitiveTopologyType = 3;
    OK(C(e->dev, CreateGraphicsPipelineState, &d, &IID_ID3D12PipelineState, (void **)p));
  }
  return *p;
}
static void barrier(Env *e, ID3D12Resource *r, uint32_t from, uint32_t to) {
  D3D12_RESOURCE_BARRIER b = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION};
  b.Transition.pResource = r; b.Transition.Subresource = ~0u; b.Transition.StateBefore = from; b.Transition.StateAfter = to;
  C(e->cl, ResourceBarrier, 1, &b);
}
enum { LIST_BYTES = TX * TY * WORDS * 4, TABLE = 32, MESH_TABLE = 64, SKIN_TABLE = 68, SKIN_FIRST = 72, CAR_TABLE = 80, CABLE_TABLE = 84, CABLE_COMMON = 96, FOG_TABLE = CABLE_COMMON + 197, SLOTS = FOG_TABLE + 6 };
static void begin(Env *e) {
  OK(C(e->al, Reset));
  OK(C(e->cl, Reset, e->al, NULL));
}
static void go(Env *e) {
  OK(C(e->cl, Close));
  void *l[] = {e->cl};
  memLimitCheck();
  C(e->q, ExecuteCommandLists, 1, l);
  OK(C(e->q, Signal, e->fence, ++e->at));
  while (C(e->fence, GetCompletedValue) < e->at) usleep(200);
}
static void aim(Env *e) {
  D3D12_VIEWPORT vp = {0, 0, TX, TY, 0, 1};
  D3D12_RECT sc = {0, 0, TX, TY};
  ID3D12DescriptorHeap *hs[] = {e->views};
  D3D12_GPU_DESCRIPTOR_HANDLE g;
  C(e->views, GetGPUDescriptorHandleForHeapStart, &g);
  C(e->cl, SetDescriptorHeaps, 1, (void *)hs);
  C(e->cl, OMSetRenderTargets, 0, NULL, 0, NULL);
  C(e->cl, RSSetViewports, 1, &vp);
  C(e->cl, RSSetScissorRects, 1, &sc);
  C(e->cl, SetGraphicsRootSignature, e->rs);
  C(e->cl, SetGraphicsRootDescriptorTable, 0, g);
  g.ptr += TABLE * (uint64_t)C(e->dev, GetDescriptorHandleIncrementSize, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  C(e->cl, SetGraphicsRootDescriptorTable, 1, g);
  C(e->cl, IASetPrimitiveTopology, 4);
  D3D12_INDEX_BUFFER_VIEW i = {C(e->ib, GetGPUVirtualAddress), 512, 57 /* R16_UINT */};
  C(e->cl, IASetIndexBuffer, &i);
}
// The index buffer: the box, the spot light's shape, and corners 3, 0, 2 for a triangle of our own.
enum { IX_BOX = 0, IX_SPOT = 36, IX_TRI = 78, IX_CAR = 81, IX_ALL = 87 };
static void set_proxy(Env *e, int i, int record, const Light *l) {
  float f[PROXY / 4] = {0};
  for (int k = 0; k < 3; k++) { f[k] = (float)l->at[k] / UNIT; f[4 + k] = (float)l->a[k]; f[8 + k] = (float)l->b[k]; }
  const uint32_t which = 0x80000000u | (uint32_t)record;   // the pixel shader's record, and a light that needs no second record
  memcpy(&f[3], &which, 4);
  f[7] = (float)l->wide / UNIT;
  f[0x70 / 4] = (float)l->r / UNIT;
  f[0x7c / 4] = l->kind == CAPSULE ? 2 * (float)l->extra / UNIT : (float)l->extra / UNIT;
  f[0x80 / 4] = 0; f[0x84 / 4] = 100;   // the light's depth range
  put(e, e->proxies, (uint64_t)i * PROXY, f, sizeof f);
}
static void set_view(Env *e, const float m[16]) { put(e, e->view_cb, 0x160, m, 64); }

static uint32_t g_words[TX * TY * WORDS];
static void start(Env *e) {
  begin(e);
  barrier(e, e->list, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
  C(e->cl, CopyBufferRegion, e->list, 0, e->zeros, 0, LIST_BYTES);
  barrier(e, e->list, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  aim(e);
}
static void finish(Env *e) {
  barrier(e, e->list, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
  C(e->cl, CopyBufferRegion, e->out, 0, e->list, 0, LIST_BYTES);
  barrier(e, e->list, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
  go(e);
  uint64_t bad = 0;
  if (!memHostRead(e->mem, C(e->out, GetGPUVirtualAddress), g_words, LIST_BYTES, &bad)) die("read the tiles");
}
static uint8_t g_hit[TY][TX];
static int tile_has(int x, int y, int light) { return g_words[(x * TY + y) * WORDS + 1 + light / 32] >> (light % 32) & 1; }

static void hits_of(int light) { for (int y = 0; y < TY; y++) for (int x = 0; x < TX; x++) g_hit[y][x] = (uint8_t)tile_has(x, y, light); }
// Compares what was set (g_hit) with the map. known: what the code gives instead, or NULL.
static void judge(const char *id, int flag, const char *what, const Map *right, const Map *known) {
  int missing = 0, extra = 0, n = 0, need = 0, open = 0, kbad = 0;
  char where[256] = ""; size_t at = 0;
  for (int y = 0; y < TY; y++) for (int x = 0; x < TX; x++) {
    const int has = g_hit[y][x];
    const Want w = right->t[y][x];
    n += has; need += w == MUST; open += w == FREE;
    if (known && ((known->t[y][x] == MUST && !has) || (known->t[y][x] == NONE && has))) kbad++;
    if ((w == MUST && !has) || (w == NONE && has)) {
      *(has ? &extra : &missing) += 1;
      if (missing + extra <= 6) at += (size_t)snprintf(where + at, sizeof where - at, " %s(%d,%d)", has ? "extra" : "missed", x, y);
    }
  }
  border(id, flag, open);
  const int ok = !missing && !extra;
  if (known) {
    if (kbad) { g_fail++; printf("  [FAIL] %s %s: %d pixels differ from the rule of the centre, which is what today's code follows; set: %d\n", id, what, kbad, n); return; }
    if (!ok) { g_gap++; printf("  [KNOWN GAP] %s %s: right is %d%s, set are %d: %d missed, %d too many\n", id, what, need, open ? " or a few more" : "", n, missing, extra); return; }
  }
  *(ok ? &g_pass : &g_fail) += 1;
  printf("  [%s] %s %s: expected %d", ok ? "ok" : "FAIL", id, what, need);
  if (open) printf(" (and %d on the border, free)", open);
  printf(", got %d", n);
  if (!ok) printf(": %d missed, %d too many:%s%s", missing, extra, where, missing + extra > 6 ? " ..." : "");
  printf("\n");
}

static void run_case(Env *e, const char *id, const char *what, const P *tri, int ntri, int kind, int first, int cull) {
  for (int flag = 0; flag < 2; flag++) {
    Map right = {0}, today = {0};
    expect(&right, tri, ntri, cull, flag);
    expect(&today, tri, ntri, cull, 0);
    const int control = !strcmp(id, "C1") && flag;
    start(e);
    if (g_miss && control) { D3D12_RECT sc = {0, 0, 12, TY}; C(e->cl, RSSetScissorRects, 1, &sc); }   // C1 covers columns 11 and 12
    C(e->cl, SetPipelineState, pipeline(e, kind, flag && !(g_off && !strcmp(id, "L2")), cull));
    C(e->cl, DrawIndexedInstanced, (uint32_t)(3 * ntri), g_extra && control ? 2 : 1, (uint32_t)first, 0, 0);   // the second one: tri_case
    finish(e);
    char t[256];
    snprintf(t, sizeof t, "%s, flag %s", what, flag ? "on" : "off");
    hits_of(0); judge(id, flag, t, &right, flag && g_today ? &today : NULL);
  }
}
static void camera(Env *e) {
  float m[16] = {0};
  m[0] = 2.0f * ZOOM / TX; m[5] = 2.0f * ZOOM / TY; m[11] = 1; m[14] = (float)NEAR / UNIT;   // depth = near / z
  set_view(e, m);
}
static void light_case(Env *e, const char *id, const char *what, Light l) {
  P tri[42];
  const int n = light_tris(&l, tri);
  set_proxy(e, 0, 0, &l); camera(e);
  char t[200]; snprintf(t, sizeof t, "%s light, %s", KIND[l.kind], what);
  run_case(e, id, t, tri, n, l.kind, l.kind == SPOT ? IX_SPOT : IX_BOX, 2);
}
// Any triangle through the point light's vertex shader: with the light at 0 and radius 1 its corners 3, 0 and 2 are (-1, -1, 1), (1, -1, 1)
// and (-1, 1, 1), and the matrix takes them to the three places wanted.
static void tri_place(Env *e, const Tri *t) {
  float v[3][4], m[16] = {0};
  for (int i = 0; i < 3; i++) { v[i][0] = (float)t->x[i] / 128 / TX - 1; v[i][1] = 1 - (float)t->y[i] / 128 / TY; v[i][2] = .5f; v[i][3] = 1; }
  for (int k = 0; k < 4; k++) {
    m[k] = (v[1][k] - v[0][k]) / 2; m[4 + k] = (v[2][k] - v[0][k]) / 2;
    m[12 + k] = v[0][k] + m[k] + m[4 + k];
  }
  Light l = {.kind = POINT, .r = UNIT, .a = {1, 0, 0}, .b = {0, 1, 0}};
  set_proxy(e, 0, 0, &l); set_view(e, m);
  l.at[0] = 4 * UNIT; set_proxy(e, 1, 0, &l);   // the planted second shape: the same light, two widths further on
}
static void tri_case(Env *e, const char *id, const char *what, Tri t) {
  P p[3]; tri_points(&t, p); tri_place(e, &t);
  run_case(e, id, what, p, 1, POINT, IX_TRI, 1);
}
#define PX(v) ((int64_t)((v) * 256))
#define TRI(a, b, c, d, f, g) ((Tri){{PX(a), PX(c), PX(f)}, {PX(b), PX(d), PX(g)}})

static void cases(Env *e) {
  static const int64_t X[3] = {1, 0, 0}, Y[3] = {0, 1, 0}, Z[3] = {0, 0, 1}, DOWN[3] = {0, -1, 0};
#define AXES(p, q) .a = {p[0], p[1], p[2]}, .b = {q[0], q[1], q[2]}
  printf("C. controls: shapes that both rules agree on\n");
  tri_case(e, "C0", "a triangle over the whole picture (the pixel shader refuses no tile)", TRI(-40, -40, 100, -40, -40, 100));
  tri_case(e, "C1", "a triangle over two pixels, well past both centres", TRI(11.0625, 5.0625, 12.9375, 5.5, 11.0625, 5.9375));

  printf("L. light tiles, the game's shaders and settings\n");
  light_case(e, "L1", "smaller than a tile and beside its centre", (Light){.kind = POINT, .at = {-392, 216, 640}, .r = 5, AXES(X, Y)});
  light_case(e, "L2", "small, across the border of two tiles", (Light){.kind = POINT, .at = {-304, 120, 640}, .r = 6, AXES(X, Y)});
  light_case(e, "L3", "small, over the corner of four tiles", (Light){.kind = POINT, .at = {-176, 32, 640}, .r = 6, AXES(X, Y)});
  light_case(e, "L4", "large: reaches 1/16 into one column and one row, stops 1/16 before others", (Light){.kind = POINT, .at = {18, 2, 704}, .r = 64, AXES(X, Y)});
  light_case(e, "L5", "large, with edges exactly on borders", (Light){.kind = POINT, .at = {16, 0, 704}, .r = 64, AXES(X, Y)});
  light_case(e, "L6", "the camera inside it", (Light){.kind = POINT, .at = {10, 5, 20}, .r = 128, AXES(X, Y)});
  light_case(e, "L7", "beside the camera, cut by the near plane", (Light){.kind = POINT, .at = {-200, 0, 64}, .r = 100, AXES(X, Y)});
  light_case(e, "L8", "above the camera, cut by the near plane", (Light){.kind = POINT, .at = {3, 150, 60}, .r = 100, AXES(X, Y)});
  light_case(e, "L9", "off to the side, near: three faces seen at an angle", (Light){.kind = POINT, .at = {-70, 45, 160}, .r = 25, AXES(X, Y)});
  light_case(e, "L10", "along the picture, thinner than a tile", (Light){.kind = CAPSULE, .at = {37, 43, 640}, .r = 4, .extra = 120, AXES(X, Y)});
  light_case(e, "L11", "pointing away from the camera", (Light){.kind = CAPSULE, .at = {100, -50, 300}, .r = 7, .extra = 90, AXES(Z, Y)});
  light_case(e, "L12", "to the right, smaller than a tile", (Light){.kind = QUAD, .at = {-100, 70, 640}, .r = 11, AXES(X, Y)});
  light_case(e, "L13", "facing away, several tiles", (Light){.kind = QUAD, .at = {-100, 70, 400}, .r = 41, AXES(Z, Y)});
  light_case(e, "L14", "to the right, thin", (Light){.kind = SPOT, .at = {-90, -37, 640}, .r = 128, .extra = 16, .wide = 4, AXES(X, Y)});
  light_case(e, "L15", "down, wide", (Light){.kind = SPOT, .at = {141, 101, 640}, .r = 192, .extra = 32, .wide = 32, AXES(DOWN, X)});
  {   // As the game does it: many lights in one draw, each with its own bit
    enum { N = 40 };
    static Map right[N], today[N];
    camera(e);
    for (int i = 0; i < N; i++) {
      const Light l = {.kind = POINT, .at = {-440 + 23 * i, 200 - 11 * i, 640}, .r = 3 + i, AXES(X, Y)};
      P t[42]; const int n = light_tris(&l, t);
      expect(&right[i], t, n, 2, 1); expect(&today[i], t, n, 2, 0);
      set_proxy(e, i, i, &l);
    }
    start(e);
    C(e->cl, SetPipelineState, pipeline(e, POINT, 1, 2));
    C(e->cl, DrawIndexedInstanced, 36, N, IX_BOX, 0, 0);
    finish(e);
    for (int i = 0; i < N; i += 13) {
      char t[80]; snprintf(t, sizeof t, "light %d of %d point lights in one draw, flag on", i, N);
      hits_of(i); char name[16]; snprintf(name, sizeof name, "L16.%d", i); judge(name, 1, t, &right[i], g_today ? &today[i] : NULL);
    }
  }

  printf("S. shapes smaller than a pixel\n");
  tri_case(e, "S1", "inside one pixel, beside its centre", TRI(6.125, 4.125, 6.375, 4.1875, 6.1875, 4.375));
  tri_case(e, "S2", "inside one pixel, the other way round (no culling)", TRI(6.125, 4.125, 6.1875, 4.375, 6.375, 4.1875));
  tri_case(e, "S3", "over the border of two pixels", TRI(9.875, 7.125, 10.125, 7.1875, 9.9375, 7.375));
  tri_case(e, "S4", "over a corner of four pixels", TRI(14.8125, 11.8125, 15.25, 11.9375, 14.9375, 12.25));
  tri_case(e, "S5", "over the centre of its pixel", TRI(20.375, 3.375, 20.6875, 3.5, 20.375, 3.6875));

  printf("W. winding of a triangle inside one pixel: culled as its corners run, not as a widened shape might\n");
  for (int back = 0; back < 2; back++) for (int cull = 2; cull < 4; cull++) {
    const Tri t = back ? TRI(6.125, 4.125, 6.1875, 4.375, 6.375, 4.1875) : TRI(6.125, 4.125, 6.375, 4.1875, 6.1875, 4.375);
    P p[3]; tri_points(&t, p);
    char id[4] = {'W', (char)('1' + 2 * back + cull - 2), 0}, w[80];
    snprintf(w, sizeof w, "seen from %s, %s faces culled", back ? "behind" : "the front", cull == 2 ? "front" : "back");
    tri_place(e, &t); run_case(e, id, w, p, 1, POINT, IX_TRI, cull);
  }

  printf("T. long and thin: the pixels past the tip stay empty\n");
  tri_case(e, "T1", "nearly level, 1/16 wide", TRI(2.125, 2.1875, 30.3125, 9.625, 2.125, 2.25));
  tri_case(e, "T2", "steep, 1/16 wide", TRI(25.125, 1.25, 25.1875, 1.25, 19.6875, 17.3125));
  tri_case(e, "T3", "level, between two rows of centres", TRI(3.25, 8.625, 31.75, 8.6875, 3.25, 8.75));
  tri_case(e, "T4", "the tip ends 1/16 before a border", TRI(4.25, 13.5625, 17.9375, 13.75, 4.25, 13.8125));

  printf("D. slanted edges that only just reach a pixel's corner, or only just don't\n");
  // The edge x + y = 21.9 reaches into the corner of pixel (10, 10); its centre is 0.64 of a pixel away, more than half a pixel.
  tri_case(e, "D1", "45 degrees, 0.1 into the corners", TRI(5.90625, 16, 15.90625, 6, 16, 16));
  tri_case(e, "D2", "45 degrees, 0.1 short of the corners", TRI(6.09375, 16, 16.09375, 6, 16.5, 16.5));
  tri_case(e, "D3", "45 degrees, from the other side", TRI(5, 5, 15.09375, 5, 5, 15.09375));
  tri_case(e, "D4", "2 to 1, close to corners", TRI(4, 16.0625, 24, 6.0625, 24, 16.0625));
  tri_case(e, "D5", "5 to 3, all three edges slanted", TRI(8.3125, 3.1875, 18.4375, 9.125, 6.1875, 15.6875));
}

// shadow depth, through the game's mesh shaders MS_VS_CascadeShadows_draw 314b115efa9b51b8 and MSNC_VS_CascadeShadows_drawskinned
// 2a81c7633a03b30b, which have no pixel shader
// They read corners packed as 24 + 24 + 16 bits (z, y, x here), up to 128 to a group, and take them through two matrices; the second one also
// reads four weights and four bone numbers for each corner and takes it through the bones first. Here: weight 1 for bone 0, which moves nothing.
enum { DEPTH16 = 55, ROW = 256, Z1 = 65536 };   // the depth format is the game's in six of its nine shadow mesh pipelines; one row of the copy
typedef struct { int64_t x[3], y[3], z[3]; } DTri;   // x and y in 1/256 of a pixel, z in 1/65536
static uint8_t g_depth[ROW * TY];
static void read_depth(Env *e) {
  barrier(e, e->shadow, D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_COPY_SOURCE);
  D3D12_TEXTURE_COPY_LOCATION from = {.pResource = e->shadow}, to = {.pResource = e->out, .Type = 1};
  to.PlacedFootprint.Footprint = (D3D12_SUBRESOURCE_FOOTPRINT){DEPTH16, TX, TY, 1, ROW};
  C(e->cl, CopyTextureRegion, &to, 0, 0, 0, &from, NULL);
  barrier(e, e->shadow, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_DEPTH_WRITE);
  go(e);
  uint64_t bad = 0;
  if (!memHostRead(e->mem, C(e->out, GetGPUVirtualAddress), g_depth, sizeof g_depth, &bad)) die("read the depth");
}
static void mesh_draw(Env *e, const DTri *t, int n, int skinned, int flag) {
  uint32_t points[4 * 96] = {0}, m[7 + 32 + 48] = {0};
  if (n > 32) die("too many triangles for one group");
  for (int i = 0; i < 3 * n; i++) {   // the matrix takes 8 pixels off again, so that corners may lie outside the picture
    const uint32_t x = (uint32_t)(t[i / 3].x[i % 3] + 8 * 256), y = (uint32_t)(t[i / 3].y[i % 3] + 8 * 256), z = (uint32_t)t[i / 3].z[i % 3];
    points[4 * i] = z << 8 | (y & 255); points[4 * i + 1] = (y >> 8 & 0xffff) | x << 16; points[4 * i + 2] = 255;
  }
  uint8_t *b = (uint8_t *)m;
  m[0] = 1; m[1] = (uint32_t)n;   // one group; its triangles, then its corners' numbers as 16 bits each
  m[3] = (uint32_t)(3 * n - 1) | (uint32_t)(n - 1) << 7;
  for (int i = 0; i < n; i++) m[7 + i] = (uint32_t)(3 * i) | (uint32_t)(3 * i + 1) << 7 | (uint32_t)(3 * i + 2) << 14;
  for (int i = 0; i < 3 * n; i++) { const uint16_t v = (uint16_t)i; memcpy(b + 28 + 4 * n + 2 * i, &v, 2); }
  const uint32_t layout = 128 << 7 | 16 << 3 | (skinned ? 2 : 0);   // the skinned one unpacks its corners only if they say so
  put(e, e->points, 0, &layout, 4); put(e, e->points, 128, points, sizeof points); put(e, e->meshlets, 0, m, sizeof m);
  begin(e);
  D3D12_CPU_DESCRIPTOR_HANDLE z = cpu_at(e, e->dsvs, 0);
  aim(e);
  C(e->cl, OMSetRenderTargets, 0, NULL, 0, &z);
  C(e->cl, ClearDepthStencilView, z, 1, 0.0f, 0, 0, NULL);
  C(e->cl, SetGraphicsRootSignature, e->mesh_rs);
  D3D12_GPU_DESCRIPTOR_HANDLE g;
  C(e->views, GetGPUDescriptorHandleForHeapStart, &g);
  const uint64_t step = C(e->dev, GetDescriptorHandleIncrementSize, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV), heap = g.ptr;
  g.ptr = heap + SKIN_FIRST * step;
  C(e->cl, SetGraphicsRootDescriptorTable, 0, g);
  g.ptr = heap + (uint64_t)(skinned ? SKIN_TABLE : MESH_TABLE) * step;
  C(e->cl, SetGraphicsRootDescriptorTable, 1, g);
  const uint64_t corners = C(e->points, GetGPUVirtualAddress);
  C(e->cl, SetGraphicsRootShaderResourceView, 2, corners);
  C(e->cl, SetGraphicsRoot32BitConstant, 3, 0, 0);
  C(e->cl, SetPipelineState, e->mesh[skinned][flag]);
  C(e->cl, DispatchMesh, 1, 1, 1);
  read_depth(e);
}
static int depth_at(int x, int y) { uint16_t v; memcpy(&v, g_depth + y * ROW + 2 * x, 2); return v; }
// The plane of the triangle at a pixel's centre, in 1/65535 of the depth range, not clamped.
static double plane(const DTri *t, int x, int y) {
  const double X = 256 * x + 128, Y = 256 * y + 128;
  const double ax = (double)(t->x[1] - t->x[0]), ay = (double)(t->y[1] - t->y[0]), bx = (double)(t->x[2] - t->x[0]), by = (double)(t->y[2] - t->y[0]);
  const double d = ax * by - ay * bx, u = ((X - (double)t->x[0]) * by - (Y - (double)t->y[0]) * bx) / d, v = (ax * (Y - (double)t->y[0]) - ay * (X - (double)t->x[0])) / d;
  return ((double)t->z[0] + u * (double)(t->z[1] - t->z[0]) + v * (double)(t->z[2] - t->z[0])) / Z1 * 65535;
}
static void depth_case(Env *e, const char *id, const char *what, int skinned, DTri t) {
  P p[3];
  for (int i = 0; i < 3; i++) p[i] = (P){t.x[i], t.y[i], 1, 256};
  Map centre = {0};
  expect(&centre, p, 1, 1, 0);
  for (int flag = 0; flag < 2; flag++) {
    Map right = {0};
    expect(&right, p, 1, 1, flag);
    mesh_draw(e, &t, 1, skinned, flag);
    int in = 0, bad = 0, edge = 0, as_plane = 0, clamped = 0; double worst = 0, off = 0;
    for (int y = 0; y < TY; y++) for (int x = 0; x < TX; x++) {
      const int v = depth_at(x, y);
      g_hit[y][x] = v != 0;
      if (!v) continue;
      double want = plane(&t, x, y); const int out = want < 0 || want > 65535;
      want = want < 0 ? 0 : want > 65535 ? 65535 : want;
      const double d = want > v ? want - v : v - want;
      if (centre.t[y][x] == MUST) { in++; if (d > 3) bad++; if (d > worst) worst = d; }
      else { edge++; as_plane += d <= 3; clamped += out; if (d > off) off = d; }
    }
    char s[256];
    snprintf(s, sizeof s, "%s mesh shader, %s, flag %s", skinned ? "skinned" : "plain", what, flag ? "on" : "off");
    judge(id, flag, s, &right, flag && (g_today || g_mesh_today) ? &centre : NULL);
    if (in) {
      // A known fault, not from the car lights' own corners: M6 widened, 4 of its 5 pixels off by 14.2/65535 at most. Any worse is new.
      const int known = !strcmp(id, "M6") && flag && !g_today && !g_mesh_today && bad && bad <= 4 && worst < 14.3;
      *(known ? &g_gap : bad ? &g_fail : &g_pass) += 1;
      printf("  [%s] %s depth where the centre is covered: %d pixels, %d off by more than 3/65535 (worst %.1f)\n", known ? "KNOWN FAULT" : bad ? "FAIL" : "ok", id, in, bad, worst);
    }
    if (edge) printf("  [OPEN] %s depth where the centre is not covered: %d pixels, %d as the triangle's plane at the centre says (clamped to 0..1 in %d), largest difference %.1f/65535\n", id, edge, as_plane, clamped, off);
  }
}
#define DT(a, b, z0, c, d, z1, f, g, z2) ((DTri){{PX(a), PX(c), PX(f)}, {PX(b), PX(d), PX(g)}, {z0, z1, z2}})
static void shadow_cases(Env *e) {
  printf("M. shadow depth through the game's mesh shader; depth read back as well\n");
  printf("  [OPEN] what depth the console writes where a triangle misses the centre: D3D's text allows depth carried on beyond the edge, kept inside the\n"
         "         viewport's range, and does not name the place in the pixel. Those values are reported below, not judged.\n");
  depth_case(e, "M1", "over the whole picture, sloped", 0, DT(-7, -7, 6000, 90, -7, 60000, -7, 60, 30000));
  depth_case(e, "M2", "inside one pixel, beside its centre", 0, DT(6.125, 4.125, 30000, 6.375, 4.1875, 31000, 6.1875, 4.375, 30500));
  depth_case(e, "M3", "over a corner of four pixels", 0, DT(14.8125, 11.8125, 20000, 15.25, 11.9375, 20000, 14.9375, 12.25, 20000));
  depth_case(e, "M4", "long and thin", 0, DT(2.125, 2.1875, 20000, 30.3125, 9.625, 40000, 2.125, 2.25, 20000));
  depth_case(e, "M5", "45 degrees, 0.1 into the corners, sloped", 0, DT(5.90625, 16, 20000, 15.90625, 6, 30000, 16, 16, 40000));
  depth_case(e, "M6", "steep: the plane leaves 0..1 within the widened pixels", 0, DT(10.125, 5.125, 1000, 12.875, 5.25, 64000, 11.375, 8.8125, 32000));
  depth_case(e, "M7", "inside one pixel, beside its centre", 1, DT(6.125, 4.125, 30000, 6.375, 4.1875, 31000, 6.1875, 4.375, 30500));
  depth_case(e, "M8", "long and thin", 1, DT(2.125, 2.1875, 20000, 30.3125, 9.625, 40000, 2.125, 2.25, 20000));
  depth_case(e, "M9", "45 degrees, 0.1 into the corners, sloped", 1, DT(5.90625, 16, 20000, 15.90625, 6, 30000, 16, 16, 40000));
}

// overhead cables, through the game's mesh shaders MSNC_VS_Cable fbaaa546233fbd52 (main picture) and MSNC_VS_Cable_LocalShadow
// 7ddeca9366d55a0d. Drawn here without a pixel shader into a depth target: what is set there was hit. The main picture's pixel shader
// b62eddf5a86df7e7 drops pixels by a pattern afterwards; that is left out here.
// A cable is a flat band along a line, turned to the camera. With p = its width in pixels the shaders draw it p + min(p, 1) / 2 wide (the
// one for shadows 0.9 of that, and never from more than 0.02 to each side): half as wide again when thin, but never widened to a whole pixel.
enum { PARTS = 8, SHIFTS = 8, ZOOM_C = 20 };   // the camera looks along z from 0; a pixel is z / 20 wide
typedef struct { double a[3], b[3], w; } Cable;   // from a to b, w to each side before the shader's own widening
static void cable_corners(const Cable *c, int shadow, double sx, double sy, double out[2 * (PARTS + 1)][3]) {   // pixel x, y and depth 1 / z
  double t[3], l = 0;
  for (int k = 0; k < 3; k++) { t[k] = c->b[k] - c->a[k]; l += t[k] * t[k]; }
  l = sqrt(l);
  for (int k = 0; k < 3; k++) t[k] /= l;
  for (int i = 0; i <= PARTS; i++) {
    double p[3];
    for (int k = 0; k < 3; k++) p[k] = (double)(float)(c->a[k] + (c->b[k] - c->a[k]) * i / PARTS);
    double n[3] = {p[1] * t[2] - p[2] * t[1], p[2] * t[0] - p[0] * t[2], p[0] * t[1] - p[1] * t[0]};
    const double nl = sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
    const double w = shadow && c->w > .02 ? .02 : c->w, px = 2 * ZOOM_C * w / p[2], h = (px + .5 * (px > 1 ? 1 : px)) * p[2] / (2 * ZOOM_C) * (shadow ? .9 : 1);
    for (int s = 0; s < 2; s++) {
      double q[3];
      for (int k = 0; k < 3; k++) q[k] = p[k] + n[k] / nl * h * (s ? 1 : -1);
      out[2 * i + s][0] = TX / 2.0 + ZOOM_C * q[0] / q[2] + sx; out[2 * i + s][1] = TY / 2.0 - ZOOM_C * q[1] / q[2] + sy; out[2 * i + s][2] = 1 / q[2];
    }
  }
}
static const int BAND[6] = {0, 1, 2, 2, 1, 3};
static void cable_draw(Env *e, const Cable *c, int shadow, int flag, double sx, double sy) {
  float v[2 * (PARTS + 1)][13] = {0};   // place 0, direction 12, half width 24, sway 28 and 32, texture place 44
  for (int i = 0; i <= PARTS; i++) for (int s = 0; s < 2; s++) {
    for (int k = 0; k < 3; k++) { v[2 * i + s][k] = (float)(c->a[k] + (c->b[k] - c->a[k]) * i / PARTS); v[2 * i + s][3 + k] = (float)(c->b[k] - c->a[k]); }
    v[2 * i + s][6] = (float)(s ? c->w : -c->w);
  }
  enum { NV = 2 * (PARTS + 1), NT = 2 * PARTS };
  uint32_t m[7 + NT + NV] = {1, NT, 0, (NV - 1) | (NT - 1) << 7};
  for (int i = 0; i < NT; i++) { const int *q = BAND + 3 * (i & 1), o = 2 * (i / 2); m[7 + i] = (uint32_t)(o + q[0]) | (uint32_t)(o + q[1]) << 7 | (uint32_t)(o + q[2]) << 14; }
  for (int i = 0; i < NV; i++) { const uint16_t n = (uint16_t)i; memcpy((uint8_t *)m + 28 + 4 * NT + 2 * i, &n, 2); }
  put(e, e->cable_points, 256, v, sizeof v); put(e, e->meshlets, 0, m, sizeof m);
  const float eye[16] = {[0] = 2.0f * ZOOM_C / TX, [5] = 2.0f * ZOOM_C / TY, [8] = (float)(2 * sx / TX), [9] = (float)(-2 * sy / TY), [11] = 1, [14] = 1};
  put(e, e->cable_cb, 1024 + 0x160, eye, sizeof eye);
  begin(e);
  D3D12_CPU_DESCRIPTOR_HANDLE z = cpu_at(e, e->dsvs, 0);
  aim(e);
  C(e->cl, OMSetRenderTargets, 0, NULL, 0, &z);
  C(e->cl, ClearDepthStencilView, z, 1, 0.0f, 0, 0, NULL);
  C(e->cl, SetGraphicsRootSignature, e->cable_rs);
  D3D12_GPU_DESCRIPTOR_HANDLE g;
  C(e->views, GetGPUDescriptorHandleForHeapStart, &g);
  const uint64_t step = C(e->dev, GetDescriptorHandleIncrementSize, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV), heap = g.ptr, corners = C(e->cable_points, GetGPUVirtualAddress);
  const uint32_t at[3] = {CABLE_COMMON, CABLE_TABLE, CABLE_TABLE + 6};
  for (uint32_t i = 0; i < 3; i++) { g.ptr = heap + at[i] * step; C(e->cl, SetGraphicsRootDescriptorTable, i, g); }
  C(e->cl, SetGraphicsRootShaderResourceView, 3, corners);
  C(e->cl, SetGraphicsRoot32BitConstant, 4, 0, 0);
  C(e->cl, SetPipelineState, e->cable[shadow][flag]);
  C(e->cl, DispatchMesh, 1, 1, 1);
  read_depth(e);
}
static void cable_case(Env *e, const char *id, const char *what, int shadow, Cable c) {
  static Map want[2][SHIFTS]; static uint8_t hit[SHIFTS][TY][TX];
  static double k[SHIFTS][2 * (PARTS + 1)][3];
  memset(want, 0, sizeof want);
  for (int i = 0; i < SHIFTS; i++) {
    cable_corners(&c, shadow, i / 8.0, (3 * i % 8) / 8.0, k[i]);
    P t[6 * PARTS];
    for (int j = 0; j < 6 * PARTS; j++) { const double *q = k[i][2 * (j / 6) + BAND[j % 6]]; t[j] = (P){(I)llrint(q[0] * 4096), (I)llrint(q[1] * 4096), 1, 4096}; }
    for (int f = 0; f < 2; f++) expect(&want[f][i], t, 2 * PARTS, 1, f);
  }
  const double *a = k[0][0], *b = k[0][2 * PARTS]; const int steep = fabs(b[1] - a[1]) > fabs(b[0] - a[0]);
  double thin = 1e9, wide = 0;
  for (int i = 0; i <= PARTS; i++) { const double *q = k[0][2 * i], d = hypot(q[3] - q[0], q[4] - q[1]); thin = fmin(thin, d); wide = fmax(wide, d); }
  printf("  %s %s cable, %s: %.2f to %.2f pixels wide as drawn, %d shifts of the camera by eighths of a pixel\n", id, shadow ? "local shadow" : "main picture", what, thin, wide, SHIFTS);
  for (int flag = 0; flag < 2; flag++) {
    int missed = 0, extra = 0, odd = 0, need = 0, got = 0, open = 0, gaps = 0, right_gaps = 0, worst = 0, change = 0, right_change = 0, in = 0, off = 0, edge = 0, edge_off = 0;
    double most = 0, edge_most = 0;
    for (int i = 0; i < SHIFTS; i++) {
      cable_draw(e, &c, shadow, flag, i / 8.0, (3 * i % 8) / 8.0);
      const Map *w = &want[flag][i], *w0 = &want[0][i];
      for (int y = 0; y < TY; y++) for (int x = 0; x < TX; x++) {
        const int v = depth_at(x, y), h = hit[i][y][x] = v != 0;
        got += h; need += w->t[y][x] == MUST; open += w->t[y][x] == FREE;
        missed += w->t[y][x] == MUST && !h; extra += w->t[y][x] == NONE && h;
        odd += (w0->t[y][x] == MUST && !h) || (w0->t[y][x] == NONE && h);
        if (i) { change += h != hit[i - 1][y][x]; right_change += (want[1][i].t[y][x] == MUST) != (want[1][i - 1].t[y][x] == MUST); }
        if (!h) continue;
        // The depth of the nearest place on the cable's middle line: across the band it hardly changes.
        double best = 1e9, d = 0;
        for (int j = 0; j < PARTS; j++) {
          const double *p = k[i][2 * j], X0 = (p[0] + p[3]) / 2, Y0 = (p[1] + p[4]) / 2, X1 = (p[6] + p[9]) / 2, Y1 = (p[7] + p[10]) / 2;
          const double L = (X1 - X0) * (X1 - X0) + (Y1 - Y0) * (Y1 - Y0); double u = ((x + .5 - X0) * (X1 - X0) + (y + .5 - Y0) * (Y1 - Y0)) / L;
          if (j && u < 0) u = 0;                     // past the cable's own ends the line goes on
          if (j < PARTS - 1 && u > 1) u = 1;
          const double D = hypot(X0 + u * (X1 - X0) - x - .5, Y0 + u * (Y1 - Y0) - y - .5);
          if (D < best) { best = D; d = 65535 * ((p[2] + p[5]) / 2 + u * ((p[8] + p[11]) / 2 - (p[2] + p[5]) / 2)); }
        }
        const double err = fabs(d - v);
        if (w0->t[y][x] == MUST) { in++; off += err > 65; most = fmax(most, err); } else { edge++; edge_off += err > 65; edge_most = fmax(edge_most, err); }
      }
      // Gaps: columns between the two ends (rows, if steep) in which nothing is set.
      const int ax = steep ? 1 : 0, n0 = (int)ceil(fmin(k[i][0][ax], k[i][2 * PARTS][ax])) + 1, n1 = (int)floor(fmax(k[i][0][ax], k[i][2 * PARTS][ax])) - 1;
      int here = 0;
      for (int n = n0 < 0 ? 0 : n0; n < n1 && n < (steep ? TY : TX); n++) {
        int any = 0, should = 0;
        for (int o = 0; o < (steep ? TX : TY); o++) { const int x = steep ? o : n, y = steep ? n : o; any |= hit[i][y][x]; should |= want[1][i].t[y][x] == MUST; }
        here += !any; right_gaps += !should;
      }
      gaps += here; if (here > worst) worst = here;
    }
    char s[400];
    snprintf(s, sizeof s, "%s flag %s: expected %d pixels over all shifts (and %d on a border, free), got %d (%d missed, %d too many); empty places along the cable %d (at worst %d in one shift; with every touched pixel %d); "
             "pixels that change from shift to shift %d (with every touched pixel %d)", id, flag ? "on" : "off", need, open, got, missed, extra, gaps, worst, right_gaps, change, right_change);
    border(id, flag, open);
    const int ok = !missed && !extra, known = flag && (g_today || g_mesh_today);
    if (known && odd) { g_fail++; printf("  [FAIL] %s; %d differ from the rule of the centre, which is what today's code follows\n", s, odd); }
    else if (known && !ok) { g_gap++; printf("  [KNOWN GAP] %s\n", s); }
    else { *(ok ? &g_pass : &g_fail) += 1; printf("  [%s] %s\n", ok ? "ok" : "FAIL", s); }
    if (in) { *(off ? &g_fail : &g_pass) += 1; printf("  [%s] %s depth where the centre is covered: %d pixels, %d off by more than 0.001 (worst %.5f)\n", off ? "FAIL" : "ok", id, in, off, most / 65535); }
    if (edge) printf("  [OPEN] %s depth where the centre is not surely covered: %d pixels, %d further than 0.001 from the cable's own depth beside it (worst %.5f)\n", id, edge, edge_off, edge_most / 65535);
  }
}
static void cable_cases(Env *e) {
  printf("B. overhead cables, the game's mesh shaders; %d pieces in one group\n", PARTS);
  cable_case(e, "B1", "slanted a little, even distance", 0, (Cable){{-3.1, .6, 4}, {3.0, -.9, 4}, .01});
  cable_case(e, "B2", "steep", 0, (Cable){{-.5, 1.7, 4}, {.4, -1.75, 4}, .015});
  cable_case(e, "B3", "running away from the camera", 0, (Cable){{-1.6, .85, 2.1}, {5.1, 1.9, 13}, .02});
  cable_case(e, "B4", "nearly level", 0, (Cable){{-3.05, .31, 4}, {3.1, .23, 4}, .008});
  cable_case(e, "B5", "45 degrees, far away", 0, (Cable){{-6.3, -5.9, 14}, {5.8, 6.2, 14}, .012});
  cable_case(e, "B6", "near, wider than two pixels", 0, (Cable){{-2.9, -1.1, 4}, {3.0, 1.2, 4}, .24});
  cable_case(e, "B7", "slanted a little, even distance", 1, (Cable){{-3.1, .6, 4}, {3.0, -.9, 4}, .01});
  cable_case(e, "B8", "running away from the camera", 1, (Cable){{-1.6, .85, 2.1}, {5.1, 1.9, 13}, .02});
}

// triangles through the camera's plane, kinds of draws, triangles without area
// Corners as seen by the camera, in 1/64, as for the lights.
static void set_corners(Env *e, float v[3][4], int plain) {
  // plain: the draw has no indices, so the corners are 0, 1 and 2: (1, -1), (1, 1), (-1, 1). Else 3, 0, 2.
  float m[16] = {0};
  for (int k = 0; k < 4; k++) {
    if (plain) { m[k] = (v[1][k] - v[2][k]) / 2; m[4 + k] = (v[1][k] - v[0][k]) / 2; m[12 + k] = v[1][k] - m[k] - m[4 + k]; }
    else { m[k] = (v[1][k] - v[0][k]) / 2; m[4 + k] = (v[2][k] - v[0][k]) / 2; m[12 + k] = v[0][k] + m[k] + m[4 + k]; }
  }
  const Light l = {.kind = POINT, .r = UNIT, .a = {1, 0, 0}, .b = {0, 1, 0}};
  set_proxy(e, 0, 0, &l); set_view(e, m);
}
static void eye_case(Env *e, const char *id, const char *what, const int64_t c[3][3]) {
  P p[3]; float v[3][4];
  for (int i = 0; i < 3; i++) {
    const int64_t x = c[i][0], y = c[i][1], z = c[i][2];
    p[i] = (P){TX * z + 2 * ZOOM * x, TY * z - 2 * ZOOM * y, z - NEAR, 2 * z};
    v[i][0] = 2.0f * ZOOM / TX * (float)x / UNIT; v[i][1] = 2.0f * ZOOM / TY * (float)y / UNIT; v[i][2] = (float)NEAR / UNIT; v[i][3] = (float)z / UNIT;
  }
  set_corners(e, v, 0);
  run_case(e, id, what, p, 1, POINT, IX_TRI, 1);
}
static void tri_clip(const Tri *t, float v[3][4]) {
  for (int i = 0; i < 3; i++) { v[i][0] = (float)t->x[i] / 128 / TX - 1; v[i][1] = 1 - (float)t->y[i] / 128 / TY; v[i][2] = .5f; v[i][3] = 1; }
}
static void other_cases(Env *e) {
  printf("N. triangles through the camera's plane: only the part in front of the near plane counts\n");
  eye_case(e, "N1", "one corner behind the camera", (const int64_t[3][3]){{-64, -40, 200}, {90, -30, 220}, {10, 60, -50}});
  eye_case(e, "N2", "two corners behind the camera", (const int64_t[3][3]){{5, 3, 300}, {-200, 40, -60}, {150, 90, -40}});
  eye_case(e, "N3", "a sliver, one corner behind", (const int64_t[3][3]){{-30, -20, 400}, {-28, -20, 400}, {40, 30, -100}});
  eye_case(e, "N4", "a floor from behind the camera to far away", (const int64_t[3][3]){{-500, -30, -20}, {500, -30, -20}, {0, -30, 900}});
  eye_case(e, "N5", "wholly in front, in perspective", (const int64_t[3][3]){{-60, -20, 150}, {130, -35, 500}, {30, 70, 300}});

  printf("K. kinds of draws, one thin triangle\n");
  const Tri t = TRI(3.125, 15.1875, 29.3125, 6.625, 3.125, 15.375);
  P p[3]; tri_points(&t, p);
  float v[3][4]; tri_clip(&t, v);
  Map right = {0}, today = {0};
  expect(&right, p, 1, 1, 1); expect(&today, p, 1, 1, 0);
  static const char *const how[4] = {"indexed", "without indices", "indexed, indirect", "without indices, indirect"};
  for (int i = 0; i < 4; i++) {
    set_corners(e, v, i & 1);
    start(e);
    C(e->cl, SetPipelineState, pipeline(e, POINT, 1, 1));
    if (i == 0) C(e->cl, DrawIndexedInstanced, 3, 1, IX_TRI, 0, 0);
    if (i == 1) C(e->cl, DrawInstanced, 3, 1, 0, 0);
    if (i == 2) C(e->cl, ExecuteIndirect, e->sig_indexed, 1, e->args, 0, NULL, 0);
    if (i == 3) C(e->cl, ExecuteIndirect, e->sig_draw, 1, e->args, 64, NULL, 0);
    finish(e); hits_of(0);
    char id[4] = {'K', (char)('1' + i), 0}, s[80]; snprintf(s, sizeof s, "%s, flag on", how[i]);
    judge(id, 1, s, &right, g_today ? &today : NULL);
  }

  printf("Z. without area. D3D's text for tiers 2 and 3: kept, treated as seen from behind, all values from the first corner. Tier 1 may drop\n"
         "   them, and which tier the console follows is not public. Reported, not judged\n");
  const Tri flat[3] = {TRI(4.25, 4.25, 9.75, 7.75, 4.25, 4.25), TRI(4.25, 4.25, 9.75, 7.75, 7, 6), TRI(12.25, 9.25, 12.25, 9.25, 12.25, 9.25)};
  static const char *const name[3] = {"two corners in one place", "three corners on a line", "three corners in one place"};
  for (int i = 0; i < 3; i++) for (int cull = 1; cull < 4; cull++) {
    tri_clip(&flat[i], v); set_corners(e, v, 0);
    start(e);
    C(e->cl, SetPipelineState, pipeline(e, POINT, 1, cull));
    C(e->cl, DrawIndexedInstanced, 3, 1, IX_TRI, 0, 0);
    finish(e); hits_of(0);
    int n = 0; for (int y = 0; y < TY; y++) for (int x = 0; x < TX; x++) n += g_hit[y][x];
    printf("  [OPEN] Z%d %s, %s: %d pixels\n", i + 1, name[i], cull == 1 ? "no culling" : cull == 2 ? "front faces culled" : "back faces culled", n);
  }
}

static void srv(Env *e, int slot, ID3D12Resource *r, uint32_t format, uint32_t n, uint32_t stride);
// distant car lights: vertex shader edb2e0267d20f90d, pixel shader b51800c51b4e77f2, one colour target, a depth test
// The vertex shader puts a square of a fixed size, parallel to the picture, at a place on a piece of road. All four corners get the same colour,
// and the same depth. Here the road runs along z and the view matrix ignores z, so that the square's place is exact: view units are pixels.
// The game's blending and the order of its corners weren't read. Here colours are added up, which counts how often each pixel is hit.
enum { CAR_PITCH = 512 };
typedef struct { int64_t x, y, size; } Car;   // centre and width in 1/256 of a pixel
static uint8_t g_light[CAR_PITCH * TY];
static float half_(uint16_t h) {   // enough for numbers from 0 up to 65504
  const int ex = h >> 10 & 31, m = h & 1023;
  return h >> 15 ? -1 : ex ? ldexpf((float)(1024 + m), ex - 25) : ldexpf((float)m, -24);
}
// What car_many and the cases outside the picture change; else one light, in front of the camera, at half the depth range.
static float g_car_w = 1, g_car_z = .5f;
static uint32_t g_car_lights = 1;
static void car_draw(Env *e, Car c, int flag, int strip, float wall) {
  float k[128] = {0};
  for (int i = 0; i < 9; i++) k[i] = 1;                         // the three colours
  k[0x34 / 4] = 1; k[0x38 / 4] = 1; k[0x48 / 4] = (float)c.size / 256; k[0x4c / 4] = .5f;
  float *m = k + 64;                                            // the camera's block: the view matrix, then the projection at 0x40
  m[12] = (float)c.x / 256; m[13] = (float)c.y / 256; m[15] = 1;
  m[16] = 2.0f / TX; m[21] = -2.0f / TY; m[28] = -1; m[29] = 1; m[30] = g_car_z; m[31] = g_car_w;
  if (g_car_lights > 1) { m[0] = m[5] = 1; }   // each at its own place; seen from the far end of its road (car_many) and with .5 at 0x4c the shader gives every light exactly 1
  put(e, e->car_cb, 0, k, sizeof k);
  begin(e); aim(e);
  D3D12_CPU_DESCRIPTOR_HANDLE rt = cpu_at(e, e->rtvs, 1), z = cpu_at(e, e->dsvs, 1);
  const float black[4] = {0};
  C(e->cl, OMSetRenderTargets, 1, &rt, 0, &z);
  C(e->cl, ClearRenderTargetView, rt, black, 0, NULL);
  C(e->cl, ClearDepthStencilView, z, 1, wall, 0, 0, NULL);
  D3D12_GPU_DESCRIPTOR_HANDLE g;
  C(e->views, GetGPUDescriptorHandleForHeapStart, &g);
  g.ptr += CAR_TABLE * (uint64_t)C(e->dev, GetDescriptorHandleIncrementSize, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  C(e->cl, SetGraphicsRootDescriptorTable, 1, g);
  C(e->cl, SetPipelineState, e->car[flag]);
  C(e->cl, IASetPrimitiveTopology, strip ? 5 : 4);
  if (strip) C(e->cl, DrawInstanced, 4, g_car_lights, 0, 0); else C(e->cl, DrawIndexedInstanced, 6, g_car_lights, IX_CAR, 0, 0);
  barrier(e, e->light_rt, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
  D3D12_TEXTURE_COPY_LOCATION from = {.pResource = e->light_rt}, to = {.pResource = e->out, .Type = 1};
  to.PlacedFootprint.Footprint = (D3D12_SUBRESOURCE_FOOTPRINT){10, TX, TY, 1, CAR_PITCH};
  C(e->cl, CopyTextureRegion, &to, 0, 0, 0, &from, NULL);
  barrier(e, e->light_rt, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
  go(e);
  uint64_t bad = 0;
  if (!memHostRead(e->mem, C(e->out, GetGPUVirtualAddress), g_light, sizeof g_light, &bad)) die("read the lights");
}
static float light_at(int x, int y) { uint16_t v; memcpy(&v, g_light + y * CAR_PITCH + 8 * x, 2); return half_(v); }
static void car_case(Env *e, const char *id, const char *what, Car c, int strip, float wall, float one) {
  const int64_t h = c.size / 2;
  const P q[4] = {{c.x + h, c.y - h, 1, 256}, {c.x + h, c.y + h, 1, 256}, {c.x - h, c.y - h, 1, 256}, {c.x - h, c.y + h, 1, 256}};
  const P t[6] = {q[0], q[1], q[2], q[2], q[1], q[3]};
  Map m[2][2] = {0};   // rule, triangle
  const int seen = wall <= g_car_z && g_car_w > 0 && g_car_z >= 0 && g_car_z <= g_car_w;
  if (seen) for (int f = 0; f < 2; f++) for (int i = 0; i < 2; i++) expect(&m[f][i], t + 3 * i, 1, 1, f);
  for (int flag = 0; flag < 2; flag++) {
    car_draw(e, c, flag, strip, wall);
    int cover = 0, twice = 0, got = 0, got2 = 0, few = 0, many = 0, odd = 0, off = 0, open = 0;
    for (int y = 0; y < TY; y++) for (int x = 0; x < TX; x++) {
      const float v = light_at(x, y) / one; const int n = (int)lrintf(v);
      int lo[2] = {0}, hi[2] = {0};
      for (int f = 0; f < 2; f++) for (int i = 0; i < 2; i++) { lo[f] += m[f][i].t[y][x] == MUST; hi[f] += m[f][i].t[y][x] != NONE; }
      cover += lo[flag] > 0; twice += lo[flag] > 1; open += lo[flag] != hi[flag]; got += n > 0; got2 += n > 1;
      few += n < lo[flag]; many += n > hi[flag]; odd += fabsf(v - (float)n) > .01f; off += n < lo[0] || n > hi[0];
    }
    char s[400];
    snprintf(s, sizeof s, "%s %s, flag %s: expected %d pixels, %d of them twice", id, what, flag ? "on" : "off", cover, twice);
    if (open) { const size_t a = strlen(s); snprintf(s + a, sizeof s - a, " (%d on a border, free)", open); }
    const size_t a = strlen(s); snprintf(s + a, sizeof s - a, "; got %d, %d twice or more; hit too seldom %d, too often %d, another colour %d", got, got2, few, many, odd);
    border(id, flag, open);
    const int ok = !few && !many && !odd;
    if (flag && g_today && !ok && !off && !odd) { g_gap++; printf("  [KNOWN GAP] %s\n", s); }
    else if (flag && g_today && (off || odd)) { g_fail++; printf("  [FAIL] %s; today's rule of the centre: %d differ\n", s, off); }
    else { *(ok ? &g_pass : &g_fail) += 1; printf("  [%s] %s\n", ok ? "ok" : "FAIL", s); }
  }
}
// Many lights in one draw: every pixel holds as many hits as the lights' triangles touch it.
static void car_many(Env *e, const char *id, const char *what, uint32_t lights, float width, int strip) {
  enum { MOST = 1024 };
  if (lights > MOST) die("too many lights");
  static struct { float a[3], b[3]; uint32_t lanes, width; } road[MOST];
  static uint32_t id_[MOST]; static int16_t lo[2][TY][TX], hi[2][TY][TX];
  memset(lo, 0, sizeof lo); memset(hi, 0, sizeof hi);
  ID3D12Resource *roads = buffer_(e, 2, 65536, 0), *ids = buffer_(e, 2, 65536, 0);
  uint32_t r = 2463534242u;
  for (uint32_t i = 0; i < lights; i++) {
    // Steps of 1/8, shifted so that no edge comes closer to a pixel's border or corner than 1/32: no free pixels.
    r ^= r << 13; r ^= r >> 17; r ^= r << 5; const float x = (float)(int)(r % (8 * (TX + 6))) / 8 - 3 + .0625f;
    r ^= r << 13; r ^= r >> 17; r ^= r << 5; const float y = (float)(int)(r % (8 * (TY + 6))) / 8 - 3 + .03125f;
    road[i].a[0] = road[i].b[0] = x; road[i].a[1] = road[i].b[1] = y; road[i].a[2] = 100000; road[i].b[2] = 200000;   // seen from this end each light is as bright as the next (from the other by chance 0.8 to 1)
   
    road[i].lanes = road[i].width = 0x00013c00; id_[i] = i | 1u << 16;
    const int64_t X = PX(x), Y = PX(y), h = PX(width) / 2;
    const P q[4] = {{X + h, Y - h, 1, 256}, {X + h, Y + h, 1, 256}, {X - h, Y - h, 1, 256}, {X - h, Y + h, 1, 256}}, t[6] = {q[0], q[1], q[2], q[2], q[1], q[3]};
    for (int f = 0; f < 2; f++) for (int k = 0; k < 2; k++) {
      static Map m; memset(&m, 0, sizeof m); expect(&m, t + 3 * k, 1, 1, f);
      for (int j = 0; j < TY; j++) for (int l = 0; l < TX; l++) { lo[f][j][l] += m.t[j][l] == MUST; hi[f][j][l] += m.t[j][l] != NONE; }
    }
  }
  put(e, roads, 0, road, lights * sizeof road[0]); put(e, ids, 0, id_, lights * 4);
  srv(e, CAR_TABLE, roads, 0, MOST, 32); srv(e, CAR_TABLE + 2, ids, 0, MOST, 4);
  g_car_lights = lights;
  for (int flag = 0; flag < 2; flag++) {
    car_draw(e, (Car){0, 0, PX(width)}, flag, strip, 0);
    int hits = 0, want = 0, few = 0, many = 0, odd = 0, open = 0;
    for (int y = 0; y < TY; y++) for (int x = 0; x < TX; x++) {
      const float v = light_at(x, y); const int n = (int)lrintf(v);
      hits += n; want += lo[flag][y][x]; open += lo[flag][y][x] != hi[flag][y][x]; few += n < lo[flag][y][x]; many += n > hi[flag][y][x]; odd += fabsf(v - (float)n) > .01f;
    }
    border(id, flag, open);
    const int ok = !few && !many && !odd && want > (int)lights / 8;
    *(ok || (flag && g_today) ? &g_pass : &g_fail) += 1;
    printf("  [%s] %s %u lights in one draw, %s, flag %s: expected %d hits, got %d; pixels hit too seldom %d, too often %d, another colour %d\n", ok ? "ok" : "FAIL", id, lights, what, flag ? "on" : "off", want, hits, few, many, odd);
  }
  g_car_lights = 1;
}
#define CAR(a, b, w) ((Car){PX(a), PX(b), PX(w)})
static void car_cases(Env *e) {
  printf("A. distant car lights, the game's shaders; colours added up to count the hits. D3D's rule is per triangle, so both triangles of a square\n"
         "   hit the pixels on the diagonal between them; the text does not speak of shared edges directly\n");
  car_draw(e, CAR(17.5, 10, 128), 0, 0, 0);
  const float one = light_at(2, 17);   // away from the diagonal
  if (!(one > 0) || light_at(32, 2) != one) die("the car light's colour: %f and %f", (double)one, (double)light_at(32, 2));
  car_case(e, "A1", "smaller than a pixel, beside its centre", CAR(6.25, 4.21875, .25), 0, 0, one);
  car_case(e, "A2", "smaller than a pixel, over a corner of four", CAR(15.03125, 8.0625, .375), 0, 0, one);
  car_case(e, "A3", "two to three pixels", CAR(21.3125, 12.125, 2.25), 0, 0, one);
  car_case(e, "A4", "nine to ten pixels", CAR(12.1875, 9.4375, 9.125), 0, 0, one);
  car_case(e, "A5", "the same, drawn as a strip", CAR(12.1875, 9.4375, 9.125), 1, 0, one);
  car_case(e, "A6", "the same, a wall just behind it", CAR(12.1875, 9.4375, 9.125), 0, .499999f, one);
  car_case(e, "A7", "the same, a wall just in front of it", CAR(12.1875, 9.4375, 9.125), 0, .500001f, one);
  car_case(e, "A8", "partly outside, left and above", CAR(.3125, -.21875, 3.5), 1, 0, one);
  car_case(e, "A9", "partly outside, right and below", CAR(34.4375, 20.15625, 2.75), 1, 0, one);
  car_case(e, "A10", "wider than the picture, its middle outside", CAR(-4.3125, 25.40625, 50.5), 1, 0, one);
  car_case(e, "A11", "wholly outside", CAR(-3.3125, 9.40625, 5.5), 1, 0, one);
  g_car_w = -1; car_case(e, "A12", "behind the camera", CAR(12.1875, 9.40625, 9.125), 1, 0, one); g_car_w = 1;
  g_car_z = 1.25f; car_case(e, "A13", "behind the end of the depth range", CAR(12.1875, 9.40625, 9.125), 1, 0, one);
  g_car_z = -.25f; car_case(e, "A14", "before the depth range", CAR(12.1875, 9.40625, 9.125), 1, 0, one); g_car_z = .5f;
  car_many(e, "A15", "smaller than a pixel, a strip", 1000, .5f, 1);
  car_many(e, "A16", "one and a half pixels, a strip", 1000, 1.5f, 1);
  car_many(e, "A17", "five and a half pixels, a list with indices", 200, 5.5f, 0);
}

// fog volumes: vertex shader ec10d7150c000b3b. The game's pixel shader 68c70ffa32ba57f3 marks slices of space in textures and is not used
// here; the box is drawn into a depth target. Same setting as the light tiles: a pixel for each tile, front faces culled
static void fog_case(Env *e, const char *id, const char *what, Light l) {   // a capsule's box: r + extra along a, r along the others
  P tri[42]; const int n = light_tris(&l, tri);
  const int64_t *a = l.a, *b = l.b, c[3] = {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
  const int64_t up[3] = {c[1] * a[2] - c[2] * a[1], c[2] * a[0] - c[0] * a[2], c[0] * a[1] - c[1] * a[0]};
  float f[PROXY / 4] = {0};
  for (int k = 0; k < 3; k++) {   // row k: how far x (y, z) goes along each of the box's axes, and the place
    f[12 + k] = (float)(a[k] * (l.r + l.extra)) / UNIT; f[16 + k] = (float)(up[k] * l.r) / UNIT; f[20 + k] = (float)(c[k] * l.r) / UNIT;
    f[15 + 4 * k] = (float)l.at[k] / UNIT;
  }
  put(e, e->fog_boxes, 0, f, sizeof f); camera(e);
  for (int flag = 0; flag < 2; flag++) {
    Map right = {0}, today = {0};
    expect(&right, tri, n, 2, flag); expect(&today, tri, n, 2, 0);
    begin(e); aim(e);
    D3D12_CPU_DESCRIPTOR_HANDLE z = cpu_at(e, e->dsvs, 0);
    C(e->cl, OMSetRenderTargets, 0, NULL, 0, &z);
    C(e->cl, ClearDepthStencilView, z, 1, 0.0f, 0, 0, NULL);
    D3D12_GPU_DESCRIPTOR_HANDLE g;
    C(e->views, GetGPUDescriptorHandleForHeapStart, &g);
    g.ptr += FOG_TABLE * (uint64_t)C(e->dev, GetDescriptorHandleIncrementSize, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    C(e->cl, SetGraphicsRootDescriptorTable, 1, g);
    C(e->cl, SetPipelineState, e->fog[flag]);
    C(e->cl, DrawIndexedInstanced, 36, 1, IX_BOX, 0, 0);
    read_depth(e);
    for (int y = 0; y < TY; y++) for (int x = 0; x < TX; x++) g_hit[y][x] = depth_at(x, y) != 0;
    char t[200]; snprintf(t, sizeof t, "fog volume, %s, flag %s", what, flag ? "on" : "off");
    judge(id, flag, t, &right, flag && g_today ? &today : NULL);
  }
}
static void fog_cases(Env *e) {
  static const int64_t X[3] = {1, 0, 0}, Y[3] = {0, 1, 0}, Z[3] = {0, 0, 1};
  printf("F. fog volumes\n");
  fog_case(e, "F1", "smaller than a tile and beside its centre", (Light){.kind = CAPSULE, .at = {-392, 216, 640}, .r = 5, .extra = 1, AXES(X, Y)});
  fog_case(e, "F2", "long and low", (Light){.kind = CAPSULE, .at = {37, 43, 640}, .r = 4, .extra = 120, AXES(X, Y)});
  fog_case(e, "F3", "pointing away from the camera", (Light){.kind = CAPSULE, .at = {100, -50, 300}, .r = 20, .extra = 90, AXES(Z, Y)});
  fog_case(e, "F4", "the camera inside it", (Light){.kind = CAPSULE, .at = {10, 5, 20}, .r = 128, .extra = 40, AXES(X, Y)});
}

static NSData *shader(const char *dir, const char *name) {
  NSData *d = [NSData dataWithContentsOfFile:[NSString stringWithFormat:@"%s/%s", dir, name]];
  if (!d.length) die("NOT RUN: %s/%s is missing", dir, name);
  return d;
}
static void srv(Env *e, int slot, ID3D12Resource *r, uint32_t format, uint32_t n, uint32_t stride) {
  D3D12_SHADER_RESOURCE_VIEW_DESC d = {.Format = format, .ViewDimension = D3D12_SRV_DIMENSION_BUFFER, .Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING};
  d.Buffer.NumElements = n; d.Buffer.StructureByteStride = stride;
  C(e->dev, CreateShaderResourceView, r, &d, cpu_at(e, e->views, (uint32_t)slot));
}
static void uav(Env *e, int slot, ID3D12Resource *r) {
  D3D12_UNORDERED_ACCESS_VIEW_DESC d = {.ViewDimension = D3D12_UAV_DIMENSION_BUFFER};
  d.Buffer.NumElements = LIST_BYTES / 4; d.Buffer.StructureByteStride = 4;
  C(e->dev, CreateUnorderedAccessView, r, NULL, &d, cpu_at(e, e->views, (uint32_t)slot));
}
static void cbv(Env *e, int slot, ID3D12Resource *r, uint32_t bytes) {
  D3D12_CONSTANT_BUFFER_VIEW_DESC d = {C(r, GetGPUVirtualAddress), bytes};
  C(e->dev, CreateConstantBufferView, &d, cpu_at(e, e->views, (uint32_t)slot));
}

static void mesh_pipeline(Env *e, ID3D12RootSignature *rs, NSData *ms, uint32_t flag, ID3D12PipelineState **out) {
  struct {
    uint32_t t0; void *rs; uint32_t t1; D3D12_SHADER_BYTECODE ms; uint32_t t2; D3D12_RASTERIZER_DESC r; uint32_t t3; D3D12_DEPTH_STENCIL_DESC d;
    uint32_t t4, dsv, t5, topo;
  } st;
  memset(&st, 0, sizeof st);
  st.t0 = D3D12_PSO_ROOT_SIGNATURE; st.rs = rs; st.t1 = D3D12_PSO_MS; st.ms = (D3D12_SHADER_BYTECODE){ms.bytes, ms.length};
  st.t2 = D3D12_PSO_RASTERIZER; st.r = (D3D12_RASTERIZER_DESC){.FillMode = 3, .CullMode = 1, .DepthClipEnable = 1, .ConservativeRaster = flag};
  st.t3 = D3D12_PSO_DEPTH_STENCIL; st.d.DepthEnable = 1; st.d.DepthWriteMask = 1; st.d.DepthFunc = 7;
  st.t4 = D3D12_PSO_DEPTH_STENCIL_FORMAT; st.dsv = DEPTH16; st.t5 = D3D12_PSO_PRIMITIVE_TOPOLOGY; st.topo = 3;
  const D3D12_PIPELINE_STATE_STREAM_DESC sd = {sizeof st, &st};
  OK(C(e->dev, CreatePipelineState, &sd, &IID_ID3D12PipelineState, (void **)out));
}
static void set_up(Env *e) {
  // Buffers, with the numbers the two shaders read. Offsets are the shaders'.
  e->ib = buffer_(e, 2, 65536, 0); e->proxies = buffer_(e, 2, 65536, 0); e->records = buffer_(e, 2, 65536, 0); e->ones = buffer_(e, 2, 65536, 0);
  e->exposure = buffer_(e, 2, 65536, 0); e->tiles_cb = buffer_(e, 2, 65536, 0); e->camera_cb = buffer_(e, 2, 65536, 0); e->view_cb = buffer_(e, 2, 65536, 0);
  e->zeros = buffer_(e, 2, 65536, 0); e->out = buffer_(e, 3, 65536, 0);
  e->list = buffer_(e, 1, 65536, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS); e->cluster = buffer_(e, 1, 65536, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  static uint8_t blank[65536];
  ID3D12Resource *const all[] = {e->ib, e->proxies, e->records, e->tiles_cb, e->camera_cb, e->view_cb, e->zeros};
  for (size_t i = 0; i < sizeof all / sizeof *all; i++) put(e, all[i], 0, blank, sizeof blank);
  static const uint16_t car[6] = {0, 1, 2, 2, 1, 3};
  uint16_t ix[IX_ALL];
  memcpy(ix + IX_CAR, car, sizeof car);
  for (int i = 0; i < 36; i++) ix[IX_BOX + i] = (uint16_t)g_box[i];
  for (int i = 0; i < 42; i++) ix[IX_SPOT + i] = (uint16_t)g_spot[i];
  ix[IX_TRI] = 3; ix[IX_TRI + 1] = 0; ix[IX_TRI + 2] = 2;
  put(e, e->ib, 0, ix, sizeof ix);
  static uint32_t w[2048];
  for (int i = 0; i < 2048; i++) w[i] = ~0u;
  put(e, e->ones, 0, w, sizeof w);                       // every light is switched on
  for (int i = 0; i < 2048; i++) w[i] = 0x63d0;          // 1000 as a half float: the farthest depth that counts
  put(e, e->exposure, 0, w, sizeof w);
  const uint32_t dims[4] = {TX, TY, 1, TILE}; const float scale[2] = {1, 1};
  put(e, e->tiles_cb, 0x50c, dims, sizeof dims); put(e, e->tiles_cb, 0x65c, scale, sizeof scale);
  const float axes[10] = {1, 0, 0, 0, 1, 0, 0, 0, 1, 1}, size[2] = {TX * TILE, TY * TILE};
  put(e, e->camera_cb, 0x10, axes, sizeof axes); put(e, e->camera_cb, 0x44, size, sizeof size);
  for (uint32_t i = 0; i < LIGHTS; i++) {
    uint32_t r[RECORD / 4] = {0};
    r[0x0c / 4] = 0x78007800;                            // radius 32768, twice
    r[0x10 / 4] = 0x3ffff;                               // no further records
    r[0x18 / 4] = 0x80003c00;                            // capsule; direction (0, 0, 1)
    r[0x1c / 4] = 0x3c003c00;
    r[0x20 / 4] = 0x00003c00;                            // second axis (1, 0, 0)
    r[0x28 / 4] = 0x3c003c00; r[0x2c / 4] = 0x3c003c00;
    r[0x54 / 4] = 0x1ff;
    r[0x7c / 4] = 0x78007800;
    put(e, e->records, (uint64_t)i * RECORD, r, sizeof r);
  }
  // Table 0 of the shaders, then table 1 at TABLE.
  D3D12_DESCRIPTOR_HEAP_DESC vh = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, SLOTS, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0}, rh = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2, 0, 0};
  OK(C(e->dev, CreateDescriptorHeap, &vh, &IID_ID3D12DescriptorHeap, (void **)&e->views));
  OK(C(e->dev, CreateDescriptorHeap, &rh, &IID_ID3D12DescriptorHeap, (void **)&e->rtvs));
  e->depths = texture(e, 16 /* R32G32_FLOAT */, 1, D3D12_RESOURCE_STATE_RENDER_TARGET);
  e->seen = texture(e, 42 /* R32_UINT */, 4, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  C(e->dev, CreateRenderTargetView, e->depths, NULL, cpu_at(e, e->rtvs, 0));
  srv(e, 2, e->exposure, 42, 2048, 0);
  cbv(e, 4, e->tiles_cb, 0x800);
  srv(e, 5, e->records, 0, LIGHTS, RECORD);
  C(e->dev, CreateShaderResourceView, e->depths, NULL, cpu_at(e, e->views, 10));
  srv(e, TABLE + 0, e->proxies, 0, LIGHTS, PROXY);
  srv(e, TABLE + 2, e->ones, 42, 2048, 0);
  cbv(e, TABLE + 3, e->camera_cb, 0x100);
  uav(e, TABLE + 4, e->cluster);
  uav(e, TABLE + 6, e->list);
  C(e->dev, CreateUnorderedAccessView, e->seen, NULL, NULL, cpu_at(e, e->views, TABLE + 8));
  cbv(e, TABLE + 9, e->view_cb, 0x200);

  D3D12_DESCRIPTOR_RANGE range = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, TABLE, 0, 0, 0};
  D3D12_ROOT_PARAMETER par[2] = {0};
  for (int i = 0; i < 2; i++) { par[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; par[i].DescriptorTable.NumDescriptorRanges = 1; par[i].DescriptorTable.pDescriptorRanges = &range; }
  D3D12_ROOT_SIGNATURE_DESC rd = {2, par, 0, NULL, 0};
  void *blob = NULL; size_t bytes = 0;
  OK(gfxSerializeRootSignature(&rd, &blob, &bytes));
  OK(C(e->dev, CreateRootSignature, 0, blob, bytes, &IID_ID3D12RootSignature, (void **)&e->rs));
  free(blob);

  // The shadow mesh shader's: groups, world matrix, view matrix in a table; the corners as a root view; the first group's number.
  e->meshlets = buffer_(e, 2, 65536, 0); e->points = buffer_(e, 2, 65536, 0); e->world_cb = buffer_(e, 2, 65536, 0); e->args = buffer_(e, 2, 65536, 0);
  put(e, e->meshlets, 0, blank, sizeof blank); put(e, e->points, 0, blank, sizeof blank); put(e, e->world_cb, 0, blank, sizeof blank);
  const uint32_t weights = 136 << 7 | 16 << 3, numbers = 140 << 7 | 16 << 3 | 5;   // start, bytes for each corner, format
  const float off[8] = {0, 0, 0, 0, 1.0f / Z1, 1.0f / 256, 1.0f / 256, 0};
  put(e, e->points, 0x18, &weights, 4); put(e, e->points, 0x20, &numbers, 4); put(e, e->points, 0x60, off, sizeof off);
  const float unit[16] = {[0] = 1, [5] = 1, [10] = 1, [15] = 1};
  const float to_clip[16] = {[0] = 2.0f / TX, [5] = -2.0f / TY, [10] = 1, [12] = -1 - 16.0f / TX, [13] = 1 + 16.0f / TY, [15] = 1};
  put(e, e->world_cb, 0, unit, sizeof unit); put(e, e->world_cb, 1024 + 0x160, to_clip, sizeof to_clip);
  D3D12_SHADER_RESOURCE_VIEW_DESC raw = {.Format = 39 /* R32_TYPELESS */, .ViewDimension = D3D12_SRV_DIMENSION_BUFFER, .Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING};
  raw.Buffer.NumElements = 16384; raw.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
  C(e->dev, CreateShaderResourceView, e->meshlets, &raw, cpu_at(e, e->views, MESH_TABLE));
  cbv(e, MESH_TABLE + 1, e->world_cb, 0x100);
  D3D12_CONSTANT_BUFFER_VIEW_DESC cd = {C(e->world_cb, GetGPUVirtualAddress) + 1024, 0x200};
  C(e->dev, CreateConstantBufferView, &cd, cpu_at(e, e->views, MESH_TABLE + 2));
  // The skinned one's: its table has a block with the first bone's number in front; the bones, 3 rows of 4 each, are in the other table.
  e->bones = buffer_(e, 2, 65536, 0);
  put(e, e->bones, 0, blank, sizeof blank); put(e, e->bones, 0, unit, 48);
  D3D12_CONSTANT_BUFFER_VIEW_DESC first = {C(e->world_cb, GetGPUVirtualAddress) + 4096, 0x100};
  C(e->dev, CreateConstantBufferView, &first, cpu_at(e, e->views, SKIN_TABLE));
  C(e->dev, CreateShaderResourceView, e->meshlets, &raw, cpu_at(e, e->views, SKIN_TABLE + 1));
  cbv(e, SKIN_TABLE + 2, e->world_cb, 0x100);
  C(e->dev, CreateConstantBufferView, &cd, cpu_at(e, e->views, SKIN_TABLE + 3));
  srv(e, SKIN_FIRST + 2, e->bones, 0, 256, 48);
  D3D12_DESCRIPTOR_HEAP_DESC dh = {D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 2, 0, 0};
  OK(C(e->dev, CreateDescriptorHeap, &dh, &IID_ID3D12DescriptorHeap, (void **)&e->dsvs));
  e->shadow = texture(e, DEPTH16, 2, D3D12_RESOURCE_STATE_DEPTH_WRITE);
  C(e->dev, CreateDepthStencilView, e->shadow, NULL, cpu_at(e, e->dsvs, 0));
  D3D12_ROOT_PARAMETER mp[4] = {par[0], par[1], {.ParameterType = 3 /* SRV */}, {.ParameterType = 1 /* constants */}};
  mp[3].Constants.Num32BitValues = 1; mp[3].Constants.ShaderRegister = 500;
  D3D12_ROOT_SIGNATURE_DESC md = {4, mp, 0, NULL, 0};
  OK(gfxSerializeRootSignature(&md, &blob, &bytes));
  OK(C(e->dev, CreateRootSignature, 0, blob, bytes, &IID_ID3D12RootSignature, (void **)&e->mesh_rs));
  free(blob);
  for (uint32_t skinned = 0; skinned < 2; skinned++) for (uint32_t flag = 0; flag < 2; flag++) mesh_pipeline(e, e->mesh_rs, e->ms[skinned], flag, &e->mesh[skinned][flag]);
  // The cables': table 1 (at CABLE_TABLE) has groups, screen, world matrix and camera; table 2 the material; table 0 is the game's long common
  // one, of which the shaders read 31 (sway: none), 55 and 89.
  e->cable_points = buffer_(e, 2, 65536, 0); e->cable_cb = buffer_(e, 2, 65536, 0);
  put(e, e->cable_points, 0, blank, sizeof blank); put(e, e->cable_cb, 0, blank, sizeof blank);
#define PART(at) ((uint32_t)(256 + (at)) << 7 | 52 << 3)   /* start, bytes for each corner, format 0: as it is */
  const uint32_t parts[5] = {PART(0), PART(28), PART(12), PART(24), PART(44)};
  put(e, e->cable_points, 0, parts, sizeof parts);
  const float ahead[3] = {0, 0, -1}, zoom_c = 2.0f * ZOOM_C / TY, one = 1, high[2] = {TX, TY}, common[4] = {TY, 1, 1, 1};
  put(e, e->cable_cb, 1024 + 0xa0, ahead, sizeof ahead); put(e, e->cable_cb, 1024 + 0x54, &zoom_c, 4); put(e, e->cable_cb, 1024 + 0x134, &zoom_c, 4);
  put(e, e->cable_cb, 2048, unit, sizeof unit); put(e, e->cable_cb, 2048 + 64, unit, sizeof unit);
  put(e, e->cable_cb, 3072 + 0x44, high, sizeof high);
  put(e, e->cable_cb, 4096 + 0xcc, common, sizeof common); put(e, e->cable_cb, 4096 + 0xf4, &one, 4);
  put(e, e->cable_cb, 5120, common + 1, 12); put(e, e->cable_cb, 6144, &one, 4);
#define CABLE_CB(slot, at, size) do { D3D12_CONSTANT_BUFFER_VIEW_DESC v_ = {C(e->cable_cb, GetGPUVirtualAddress) + (at), (size)}; C(e->dev, CreateConstantBufferView, &v_, cpu_at(e, e->views, (slot))); } while (0)
  CABLE_CB(CABLE_TABLE, 7168, 0x100); CABLE_CB(CABLE_TABLE + 2, 3072, 0x100); CABLE_CB(CABLE_TABLE + 3, 2048, 0x100); CABLE_CB(CABLE_TABLE + 4, 1024, 0x200);
  CABLE_CB(CABLE_TABLE + 5, 6144, 0x100); CABLE_CB(CABLE_TABLE + 6, 5120, 0x100);
  C(e->dev, CreateShaderResourceView, e->meshlets, &raw, cpu_at(e, e->views, CABLE_TABLE + 1));
  CABLE_CB(CABLE_COMMON + 31, 7168, 0x100); CABLE_CB(CABLE_COMMON + 55, 4096, 0x200);
  srv(e, CABLE_COMMON + 89, e->zeros, 0, 256, 48);
  const D3D12_DESCRIPTOR_RANGE long_range = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 197, 0, 0, 0}, six = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 6, 0, 0, 0};
  D3D12_ROOT_PARAMETER cp[5] = {par[0], par[1], par[1], {.ParameterType = 3}, {.ParameterType = 1}};
  cp[0].DescriptorTable.pDescriptorRanges = &long_range; cp[1].DescriptorTable.pDescriptorRanges = &six; cp[2].DescriptorTable.pDescriptorRanges = &six;
  cp[4].Constants.Num32BitValues = 2; cp[4].Constants.ShaderRegister = 500;
  D3D12_ROOT_SIGNATURE_DESC cr = {5, cp, 0, NULL, 0};
  OK(gfxSerializeRootSignature(&cr, &blob, &bytes));
  OK(C(e->dev, CreateRootSignature, 0, blob, bytes, &IID_ID3D12RootSignature, (void **)&e->cable_rs));
  free(blob);
  for (uint32_t i = 0; i < 2; i++) for (uint32_t flag = 0; flag < 2; flag++) mesh_pipeline(e, e->cable_rs, e->cable_ms[i], flag, &e->cable[i][flag]);
  // The fog volumes': the boxes, the screen and the camera in table 1, the tiles in table 0.
  e->fog_boxes = buffer_(e, 2, 65536, 0);
  put(e, e->fog_boxes, 0, blank, sizeof blank);
  srv(e, FOG_TABLE, e->fog_boxes, 0, 16, PROXY); cbv(e, FOG_TABLE + 1, e->camera_cb, 0x100); cbv(e, FOG_TABLE + 5, e->view_cb, 0x200); cbv(e, 9, e->tiles_cb, 0x800);
  for (uint32_t flag = 0; flag < 2; flag++) {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d = {0};
    d.pRootSignature = e->rs; d.VS = (D3D12_SHADER_BYTECODE){e->fog_vs.bytes, e->fog_vs.length};
    d.SampleMask = ~0u; d.SampleDesc.Count = 1; d.PrimitiveTopologyType = 3; d.DSVFormat = DEPTH16;
    d.RasterizerState = (D3D12_RASTERIZER_DESC){.FillMode = 3, .CullMode = 2, .DepthClipEnable = 1, .ConservativeRaster = flag};
    d.DepthStencilState.DepthEnable = 1; d.DepthStencilState.DepthWriteMask = 1; d.DepthStencilState.DepthFunc = 7;
    OK(C(e->dev, CreateGraphicsPipelineState, &d, &IID_ID3D12PipelineState, (void **)&e->fog[flag]));
  }
  // The car lights': a piece of road, a block of numbers, one light on it, the camera; the pixel shader's brightness is in table 0.
  e->car_cb = buffer_(e, 2, 65536, 0);
  put(e, e->car_cb, 0, blank, sizeof blank);
  struct { float a[3], b[3]; uint32_t lanes, width; } road = {{0, 0, 10}, {0, 0, 20}, 0x00013c00, 0x00013c00};
  const uint32_t id = 0x00010000; const float bright[2] = {0, 1};
  put(e, e->car_cb, 1024, &road, sizeof road); put(e, e->car_cb, 2048, &id, 4); put(e, e->car_cb, 4096, bright, sizeof bright);
  D3D12_SHADER_RESOURCE_VIEW_DESC rv = {.ViewDimension = D3D12_SRV_DIMENSION_BUFFER, .Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING};
  rv.Buffer.FirstElement = 32; rv.Buffer.NumElements = 1; rv.Buffer.StructureByteStride = 32;
  C(e->dev, CreateShaderResourceView, e->car_cb, &rv, cpu_at(e, e->views, CAR_TABLE));
  rv.Buffer.FirstElement = 512; rv.Buffer.StructureByteStride = 4;
  C(e->dev, CreateShaderResourceView, e->car_cb, &rv, cpu_at(e, e->views, CAR_TABLE + 2));
  cbv(e, CAR_TABLE + 1, e->car_cb, 0x100);
  D3D12_CONSTANT_BUFFER_VIEW_DESC eye = {C(e->car_cb, GetGPUVirtualAddress) + 256, 0x100}, lamp = {C(e->car_cb, GetGPUVirtualAddress) + 4096, 0x100};
  C(e->dev, CreateConstantBufferView, &eye, cpu_at(e, e->views, CAR_TABLE + 3));
  C(e->dev, CreateConstantBufferView, &lamp, cpu_at(e, e->views, 21));
  e->light_rt = texture(e, 10 /* R16G16B16A16_FLOAT, the game's */, 1, D3D12_RESOURCE_STATE_RENDER_TARGET);
  e->light_ds = texture(e, 20 /* D32_FLOAT_S8X24, the game's */, 2, D3D12_RESOURCE_STATE_DEPTH_WRITE);
  C(e->dev, CreateRenderTargetView, e->light_rt, NULL, cpu_at(e, e->rtvs, 1));
  C(e->dev, CreateDepthStencilView, e->light_ds, NULL, cpu_at(e, e->dsvs, 1));
  for (uint32_t flag = 0; flag < 2; flag++) {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d = {0};
    d.pRootSignature = e->rs;
    d.VS = (D3D12_SHADER_BYTECODE){e->car_vs.bytes, e->car_vs.length}; d.PS = (D3D12_SHADER_BYTECODE){e->car_ps.bytes, e->car_ps.length};
    d.SampleMask = ~0u; d.SampleDesc.Count = 1;
    d.RasterizerState = (D3D12_RASTERIZER_DESC){.FillMode = 3, .CullMode = 1, .DepthClipEnable = 1, .ConservativeRaster = flag};
    d.DepthStencilState.DepthEnable = 1; d.DepthStencilState.DepthFunc = 7;
    d.PrimitiveTopologyType = 3; d.NumRenderTargets = 1; d.RTVFormats[0] = 10; d.DSVFormat = 20;
    d.BlendState.RenderTarget[0] = (D3D12_RENDER_TARGET_BLEND_DESC){.BlendEnable = 1, .SrcBlend = 2, .DestBlend = 2, .BlendOp = 1, .SrcBlendAlpha = 2, .DestBlendAlpha = 2, .BlendOpAlpha = 1, .RenderTargetWriteMask = 15};
    OK(C(e->dev, CreateGraphicsPipelineState, &d, &IID_ID3D12PipelineState, (void **)&e->car[flag]));
  }
  // Indirect draws: the arguments of the indexed one at 0, of the plain one at 64.
  const uint32_t indexed[5] = {3, 1, IX_TRI, 0, 0}, plain[4] = {3, 1, 0, 0};
  put(e, e->args, 0, indexed, sizeof indexed); put(e, e->args, 64, plain, sizeof plain);
  D3D12_INDIRECT_ARGUMENT_DESC a1 = {.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED}, a0 = {.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW};
  D3D12_COMMAND_SIGNATURE_DESC s1 = {20, 1, &a1, 0}, s0 = {16, 1, &a0, 0};
  OK(C(e->dev, CreateCommandSignature, &s1, NULL, &IID_IUnknown, &e->sig_indexed));
  OK(C(e->dev, CreateCommandSignature, &s0, NULL, &IID_IUnknown, &e->sig_draw));

  begin(e);
  const float near_far[4] = {200, 100, 0, 0};
  D3D12_CPU_DESCRIPTOR_HANDLE rt = cpu_at(e, e->rtvs, 0);
  C(e->cl, OMSetRenderTargets, 1, &rt, 0, NULL);
  C(e->cl, ClearRenderTargetView, rt, near_far, 0, NULL);
  barrier(e, e->depths, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
  go(e);
}

#include "car_light_time.inc"
static int run(int argc, char **argv) {
  @autoreleasepool {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc < 2) die("NOT RUN: argument 1 is the folder with the game's light tile shaders");
    const int timed = argc == 6 && !strcmp(argv[2], "time");   // car_light_time.inc
    const int rule = (argc == 3 || argc == 4) && !strcmp(argv[2], "rule");
    for (int i = timed || rule ? argc : 2; i < argc; i++) {
      if (!strcmp(argv[i], "today")) g_today = 1; else if (!strcmp(argv[i], "mesh")) g_mesh_today = 1; else if (!strcmp(argv[i], "miss")) g_miss = 1;
      else if (!strcmp(argv[i], "extra")) g_extra = 1; else if (!strcmp(argv[i], "off")) g_off = 1;
      else die("unknown argument %s", argv[i]);
    }
    if (g_off && g_today) die("off says nothing together with today: today's code ignores the flag anyway");
    setenv("XNATIVE_NO_STAGE_CACHE", "1", 1);   // nothing of this goes into a cache of the game
    setenv("XNATIVE_CONSERVATIVE", "1", 0);   // mesh shaders too: unset widens only light tiles, fog and car lights
    Env env = {0}, *e = &env;
    for (int i = 0; i < KINDS; i++) e->vs[i] = shader(argv[1], BLOB[i]);
    e->ps = shader(argv[1], "c6e7c24c4979fc23.p.bin");
    e->ms[0] = shader(argv[1], "314b115efa9b51b8.g.bin"); e->ms[1] = shader(argv[1], "2a81c7633a03b30b.g.bin");
    e->cable_ms[0] = shader(argv[1], "fbaaa546233fbd52.g.bin"); e->cable_ms[1] = shader(argv[1], "7ddeca9366d55a0d.g.bin");
    e->fog_vs = shader(argv[1], "ec10d7150c000b3b.g.bin");
    e->car_vs = shader(argv[1], "edb2e0267d20f90d.g.bin"); e->car_ps = shader(argv[1], "b51800c51b4e77f2.p.bin");
    signal(SIGALRM, on_alarm); alarm(120);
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
    OK(C(e->dev, CreateCommandAllocator, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, (void **)&e->al));
    OK(C(e->dev, CreateCommandList, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, e->al, NULL, &IID_ID3D12GraphicsCommandList6, (void **)&e->cl));
    OK(C(e->cl, Close));
    build_indices();
    set_up(e);
    if (timed) { const int rc = car_time(e, (uint32_t)atoi(argv[3]), atoi(argv[4]) != 0, atoi(argv[5])); execDrain(g_exec); fflush(stdout); _exit(memLimitRc(rc)); }
    if (rule) { const int rc = car_rule(e, argc == 4 ? argv[3] : NULL); execDrain(g_exec); fflush(stdout); _exit(memLimitRc(rc)); }
    cases(e);
    cable_cases(e);
    shadow_cases(e);
    other_cases(e);
    car_cases(e);
    fog_cases(e);
    execDrain(g_exec);
    const int list = borders_differ(), planted = g_miss || g_extra || g_off;
    printf("=== %d right, %d wrong, %d known gap, %d faults%s%s ===\n", g_pass, g_fail, g_gap, g_faults, g_today ? " (today's rule expected)" : "",
           g_miss ? " (planted: a pixel missed in C1)" : g_extra ? " (planted: pixels too many in C1)" : g_off ? " (planted: L2 without the flag)" : "");
    fflush(stdout);
    _exit(memLimitRc(planted ? !(g_fail == 1 && !g_faults && !list) : g_fail || g_faults || list));   // the driver takes the rest back
  }
}
int main(int argc, char **argv) { return memLimitRc(run(argc, argv)); }
