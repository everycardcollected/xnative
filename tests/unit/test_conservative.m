// Conservative rasterisation on the real GPU: the text conservativeVertex (src/gpuc/compile/vertex.c) puts into a vertex
// program, over a program that hands back its corner. Every pixel is compared with the exact overlap of triangle and pixel
// square (separating axes, in doubles; shares nothing with the shader), its value and depth with the triangle's own plane.
// --plain: the same triangles as Metal draws them; must fail.
#import <Metal/Metal.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "exec.h"
#include "gpuc.h"
enum { W = 48, H = 32, KINDS = 16 };
static const int OF_MESH[KINDS - 10] = {0, 1, 2, 7, 8, 9};   // the mesh kinds, by the kind whose triangles they take
typedef struct { float pos[4]; float val[4]; } Vtx;
typedef struct { uint64_t user, window, views, samplers; uint32_t nviews, nsamplers; uint64_t fault; uint32_t addr_hi[2]; uint64_t scratch; uint32_t dispatch[3], tag, group_base[3], pad1; } Env;
static double rnd(double a, double b) { return a + (b - a) * drand48(); }
// How far (pixels) the triangle reaches into the square of pixel x, y: below 0 it misses it.
static double overlap(double t[3][2], int x, int y) {
  double best = 1e30;
  for (int k = 0; k < 5; k++) {
    double nx = k == 0, ny = k == 1;
    if (k > 1) { int a = k - 2, b = (a + 1) % 3; nx = t[b][1] - t[a][1]; ny = t[a][0] - t[b][0]; double l = hypot(nx, ny); if (l == 0) continue; nx /= l; ny /= l; }
    double lo = 1e30, hi = -1e30;
    for (int i = 0; i < 3; i++) { double q = t[i][0] * nx + t[i][1] * ny; lo = fmin(lo, q); hi = fmax(hi, q); }
    double c = (x + 0.5) * nx + (y + 0.5) * ny, r = 0.5 * (fabs(nx) + fabs(ny));
    best = fmin(best, fmin(hi - (c - r), (c + r) - lo));
  }
  return best;
}
// The part of a triangle with w > e, as a polygon in pixels.
static int clipW(const Vtx *v, double out[4][2], double e) {
  int n = 0;
  for (int i = 0; i < 3; i++) {
    const float *a = v[i].pos, *b = v[(i + 1) % 3].pos; double wa = a[3], wb = b[3];
    if (wa > e) { out[n][0] = (a[0] / wa + 1) * W / 2; out[n++][1] = (1 - a[1] / wa) * H / 2; }
    if ((wa > e) != (wb > e)) { double t = (e - wa) / (wb - wa); out[n][0] = ((a[0] + t * (b[0] - a[0])) / e + 1) * W / 2; out[n++][1] = (1 - (a[1] + t * (b[1] - a[1])) / e) * H / 2; }
  }
  return n;
}
int main(int argc, char **argv) {
  int plain = argc > 1 && !strcmp(argv[1], "--plain");
  _Static_assert(WIDE_SLICES == EXEC_WIDE_MESH_SLICES && WIDE_PRIMS == EXEC_WIDE_MESH_PRIMS && WIDE_SLICES * WIDE_PRIMS >= 128 && 3 * WIDE_PRIMS <= 256, "mesh copies");
  @autoreleasepool {
    id<MTLDevice> d = MTLCreateSystemDefaultDevice(); if (!d) { puts("no GPU"); return 1; }
    gpuProgram prog = {.stage = GPU_VERTEX, .flags = GPU_F_CONSERVATIVE}; C c; memset(&c, 0, sizeof c); c.p = &prog; c.params = 1;
    Text t = {0};
    textAdd(&t, "#include <metal_stdlib>\nusing namespace metal;\n"
      "struct gpuEnv { ulong user, window, views, samplers; uint nviews, nsamplers; ulong fault; uint addr_hi[2]; ulong scratch; uint dispatch[3], tag; uint group_base[3], pad1; };\n"
      "struct Vtx { float4 pos, val; };\nstruct Raw { float4 pos; uint4 p0; };\nstruct Out { float4 pos [[position, invariant]]; float clip [[clip_distance]] [6]; float4 a0 [[user(a0)]]; };\n"
      "static Raw g_run(constant gpuEnv &env, uint vertex_, uint instance_, uint fv_, uint fi_) { device const Vtx *u = (device const Vtx *)env.user; Raw r; r.pos = u[fv_].pos; r.p0 = as_type<uint4>(u[fv_].val); return r; }\n"
      "vertex Out vs(constant gpuEnv &env [[buffer(0)]], uint v_ [[vertex_id]], uint bv_ [[base_vertex]], uint i_ [[instance_id]], uint bi_ [[base_instance]]) {\nuint v = v_ - bv_, i = i_ - bi_;\nRaw r;\n");
    if (plain) textAdd(&t, "float4 box_ = 1.0f; float2 zc_ = 1.0f; r = g_run(env, env.scratch ? ((device const uint *)env.scratch)[v_] : v_, i, env.scratch ? ((device const uint *)env.scratch)[v_] + env.group_base[1] : v_, i_);\n");
    else conservativeVertex(&c, &t, "", 0);
    textAdd(&t, "Out o; o.pos = r.pos;\n"); conservativeClipText(&t, 0);
    textAdd(&t, "o.a0 = as_type<float4>(r.p0); return o; }\n"
      "struct In { float4 pos [[position]]; float4 a0 [[user(a0)]]; };\nfragment float4 fs(In i [[stage_in]]) { return float4(i.a0.x, i.pos.z, i.a0.z, 1.0f); }\n");
    NSError *er = nil; id<MTLLibrary> lib = [d newLibraryWithSource:@(t.p) options:nil error:&er];
    if (!lib) { printf("compile: %s\n", er.localizedDescription.UTF8String); return 1; }
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new]; pd.vertexFunction = [lib newFunctionWithName:@"vs"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
    // The same corners through a mesh program: two groups of 128 triangles, one of them (group addr_hi[0], place nviews, corners from nsamplers on) is the
    // triangle, all others are culled. Only the right copy of the right group may draw it.
    gpuProgram mprog = {.stage = GPU_MESH, .flags = GPU_F_CONSERVATIVE, .mesh_vertices = 128, .mesh_primitives = 128, .mesh_topology = 2}; C mc; memset(&mc, 0, sizeof mc); mc.p = &mprog; mc.params = 1;
    int wide = meshWide(&mprog, 0, 16, 32, 4, 0, 0); if (wide != 2) { printf("meshWide: %d\n", wide); return 1; }
    if (plain) wide = 1;
    Text mt = {0};
    textAdd(&mt, "#include <metal_stdlib>\nusing namespace metal;\n"
      "struct gpuEnv { ulong user, window, views, samplers; uint nviews, nsamplers; ulong fault; uint addr_hi[2]; ulong scratch; uint dispatch[3], tag; uint group_base[3], pad1; };\n"
      "struct Vtx { float4 pos, val; };\nstruct Raw { float4 pos; uint4 p0; };\nstruct Vertex { float4 pos [[position, invariant]];\n");
    outputMembers(&mc, &mt);
    textAdd(&mt, "float clip [[clip_distance]] [6];\n};\nstruct Primitive { bool culled [[primitive_culled]]; };\nusing Mesh = mesh<Vertex, Primitive, %d, %d, topology::triangle>;\n", wide == 2 ? 129 : 128, wide == 2 ? 43 : 128);
    meshWideText(&mc, &mt, wide, 0, 4);
    textAdd(&mt, "[[mesh, max_total_threads_per_threadgroup(128)]] void ms(Mesh mesh_, constant gpuEnv &env [[buffer(0)]], uint3 group_ [[threadgroup_position_in_grid]], uint3 groups_ [[threadgroups_per_grid]], uint simd_ [[thread_index_in_simdgroup]], uint sg_ [[simdgroup_index_in_threadgroup]]) {\nconst uint index_ = sg_ * 32u + simd_;\n");
    meshWideStart(&mprog, &mt, wide, 4);
    textAdd(&mt, "Raw o_ = {}; uint prim_ = 0x80000000u; bool mine_ = g_number(group_, groups_, env) == env.addr_hi[0] && groups_.x == 2u; device const Vtx *u = (device const Vtx *)env.user;\n"
      "const uint k = index_ - env.nsamplers; if (k < 3u) { o_.pos = u[k].pos; o_.p0 = as_type<uint4>(u[k].val); }\nif (mine_ && index_ == env.nviews) prim_ = env.nsamplers | (env.nsamplers + 1u) << 10 | (env.nsamplers + 2u) << 20;\n"
      "WIDE_OUT(o_, true, prim_, index_) WIDE_COUNT(sg_ == 0u && simd_ == 0u, 128u)");
    meshWideEnd(&mt, wide, 0); textAdd(&mt, "\n}\n");
    id<MTLLibrary> mlib = [d newLibraryWithSource:@(mt.p) options:nil error:&er];
    if (!mlib) { printf("mesh compile: %s\n", er.localizedDescription.UTF8String); return 1; }
    MTLMeshRenderPipelineDescriptor *md = [MTLMeshRenderPipelineDescriptor new]; md.meshFunction = [mlib newFunctionWithName:@"ms"]; md.fragmentFunction = pd.fragmentFunction; md.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA32Float;
    id<MTLRenderPipelineState> mps = [d newRenderPipelineStateWithMeshDescriptor:md options:0 reflection:nil error:&er];
    if (!mps) { printf("mesh pipeline: %s\n", er.localizedDescription.UTF8String); return 1; }
    pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA32Float; id<MTLRenderPipelineState> ps = [d newRenderPipelineStateWithDescriptor:pd error:&er];
    if (!ps) { printf("pipeline: %s\n", er.localizedDescription.UTF8String); return 1; }
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float width:W height:H mipmapped:NO]; td.usage = MTLTextureUsageRenderTarget; td.storageMode = MTLStorageModeShared;
    id<MTLTexture> tex = [d newTextureWithDescriptor:td]; id<MTLCommandQueue> q = [d newCommandQueue];
    id<MTLBuffer> vb = [d newBufferWithLength:4096 options:0], ib = [d newBufferWithLength:4096 options:0], arg = [d newBufferWithLength:64 options:0];
    static const char *const names[KINDS] = {"any size", "smaller than a pixel", "long and thin", "indexed, base vertex", "indirect, indexed", "strip, indexed", "strip", "camera plane", "near and far plane", "no depth clip", "mesh, any size", "mesh, small", "mesh, thin", "mesh, camera plane", "mesh, near and far", "mesh, no depth clip"};
    int failed = 0; srand48(7);
    for (int row = 0; row < KINDS; row++) {
      const int mesh = row >= 10, kind = mesh ? OF_MESH[row - 10] : row;
      long missing = 0, extra = 0, wrong = 0, seen = 0, near = 0, flat = 0; double steep = 0; double worst = 0;
      for (int n = 0; n < 150; n++) {
        Vtx *v = vb.contents; uint32_t *ix = ib.contents; memset(v, 0, 4096); memset(ix, 0, 4096);
        int strip = kind == 5 || kind == 6, idx = kind >= 3 && kind <= 5, base = idx ? 5 : 0, nv = strip ? 4 : 3, first = idx ? 6 : 0;
        double cx = rnd(-0.8, 0.8), cy = rnd(-0.8, 0.8), sz = kind == 1 ? 0.03 : rnd(0.05, 1.2), an = rnd(0, 6.28);
        for (int k = 0; k < nv; k++) {
          double x = cx + rnd(-sz, sz), y = cy + rnd(-sz, sz), w = rnd(1, 4);
          if (kind == 2) { double l = k == 0 ? -0.7 : k == 1 ? 0.7 : 0.6, s = k == 2 ? 0.02 : 0; x = cx * 0.2 + l * cos(an) - s * sin(an); y = cy * 0.2 + l * sin(an) + s * cos(an); }
          Vtx *o = &v[base + k]; double z = kind >= 8 ? rnd(-0.6, 1.6) : rnd(0.3, 0.6);
          if (kind == 7) { w = k == n % 3 ? rnd(-2, -0.3) : rnd(0.5, 3); o->pos[0] = rnd(-2, 2); o->pos[1] = rnd(-2, 2); o->pos[2] = 0.4 * w; }
          else { o->pos[0] = x * w; o->pos[1] = y * w; o->pos[2] = z * w; }
          o->pos[3] = w; o->val[0] = rnd(-3, 3); uint32_t whole = 0x7fc01234u; memcpy(&o->val[1], &whole, 4); o->val[2] = 5.0f;
          ix[first + k] = k;
        }
        Env e = {0}; e.user = vb.gpuAddress; float h[2] = {1.0f / W, 1.0f / H}; memcpy(&e.group_base[2], &h[0], 4); memcpy(&e.dispatch[2], &h[1], 4);
        if (idx) { e.scratch = ib.gpuAddress; e.group_base[0] = 2; e.group_base[1] = base; }
        if (strip) e.group_base[0] |= 4;
        if (kind != 9) e.group_base[0] |= 8;
        if (mesh) { memcpy(&e.group_base[1], h, 8); e.dispatch[0] = n & 1 ? 2 : 0; e.dispatch[1] = e.dispatch[2] = n & 1; e.addr_hi[0] = n / 2 % 2; e.nviews = n * 37 % 128; e.nsamplers = n * 29 % 126; }
        uint32_t *a = arg.contents, cnt = strip ? 6 : 3;
        if (kind == 4) { a[0] = cnt; a[1] = 1; a[2] = first; a[3] = base; a[4] = 0; uint64_t g = arg.gpuAddress; e.dispatch[0] = (uint32_t)g; e.dispatch[1] = (uint32_t)(g >> 32); e.group_base[1] = 77; a[8] = cnt; a[9] = 1; a[10] = first; a[11] = 0; }
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new]; rp.colorAttachments[0].texture = tex; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0); rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLCommandBuffer> cb = [q commandBuffer]; id<MTLRenderCommandEncoder> r = [cb renderCommandEncoderWithDescriptor:rp];
        [r setDepthClipMode:plain && kind != 9 ? MTLDepthClipModeClip : MTLDepthClipModeClamp];
        if (mesh) {
          [r setRenderPipelineState:mps]; [r setMeshBytes:&e length:sizeof e atIndex:0]; [r useResource:vb usage:MTLResourceUsageRead stages:MTLRenderStageMesh];
          [r drawMeshThreadgroups:MTLSizeMake(2 * WIDE_SLICES, 1, 1) threadsPerObjectThreadgroup:MTLSizeMake(1, 1, 1) threadsPerMeshThreadgroup:MTLSizeMake(128, 1, 1)];
        } else {
        [r setRenderPipelineState:ps]; [r setVertexBytes:&e length:sizeof e atIndex:0]; [r useResource:vb usage:MTLResourceUsageRead stages:MTLRenderStageVertex]; [r useResource:ib usage:MTLResourceUsageRead stages:MTLRenderStageVertex]; [r useResource:arg usage:MTLResourceUsageRead stages:MTLRenderStageVertex];
        if (kind == 4) [r drawPrimitives:MTLPrimitiveTypeTriangle indirectBuffer:arg indirectBufferOffset:32];
        else [r drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:first vertexCount:cnt];
        }
        [r endEncoding]; [cb commit]; [cb waitUntilCompleted];
        if (cb.error) { printf("GPU: %s\n", cb.error.localizedDescription.UTF8String); return 1; }
        static float px[H][W][4]; [tex getBytes:px bytesPerRow:sizeof px[0] fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
        double tri[2][3][2]; int nt = 0; Vtx *p = v + base;
        if (kind == 7) { double poly[4][2]; int m = clipW(p, poly, 1e-6); for (int k = 1; k + 1 < m; k++) { memcpy(tri[nt][0], poly[0], 16); memcpy(tri[nt][1], poly[k], 16); memcpy(tri[nt++][2], poly[k + 1], 16); } }
        else for (nt = 0; nt < (strip ? 2 : 1); nt++) for (int k = 0; k < 3; k++) { double w = p[nt + k].pos[3]; tri[nt][k][0] = (p[nt + k].pos[0] / w + 1) * W / 2; tri[nt][k][1] = (1 - p[nt + k].pos[1] / w) * H / 2; }
        for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) {
          double o = -1e30; for (int k = 0; k < nt; k++) o = fmax(o, overlap(tri[k], x, y));
          int on = px[y][x][3] != 0; seen += on;
          if (fabs(o) < 0.02) { near++; continue; }
          if (kind == 8 && o > 0) {   // cut at the near and far plane where the plane of the triangle passes 0 and 1 at the pixel's centre
            double (*c3)[2] = tri[0], a3 = (c3[1][0] - c3[0][0]) * (c3[2][1] - c3[0][1]) - (c3[2][0] - c3[0][0]) * (c3[1][1] - c3[0][1]), X3 = x + 0.5 - c3[0][0], Y3 = y + 0.5 - c3[0][1];
            double e1 = (X3 * (c3[2][1] - c3[0][1]) - Y3 * (c3[2][0] - c3[0][0])) / a3, e2 = (Y3 * (c3[1][0] - c3[0][0]) - X3 * (c3[1][1] - c3[0][1])) / a3;
            double zc = (1 - e1 - e2) * p[0].pos[2] / p[0].pos[3] + e1 * p[1].pos[2] / p[1].pos[3] + e2 * p[2].pos[2] / p[2].pos[3];
            if (fabs(a3) < 1 || fabs(zc) < 0.01 || fabs(zc - 1) < 0.01) { near++; continue; }
            if (zc < 0 || zc > 1) { int in = 1; for (int k = 0; k < 3; k++) in &= p[k].pos[2] >= 0 && p[k].pos[2] <= p[k].pos[3]; if (in) { near++; continue; } if (on) extra++; continue; }
          }
          if (o > 0 && !on) missing++;
          if (o < 0 && on) { extra++; worst = fmax(worst, -o); }
          if (!on || strip || kind == 7) continue;
          if (px[y][x][2] != 5.0f) { wrong++; continue; }
          double (*q3)[2] = tri[0], A = (q3[1][0] - q3[0][0]) * (q3[2][1] - q3[0][1]) - (q3[2][0] - q3[0][0]) * (q3[1][1] - q3[0][1]), X = x + 0.5 - q3[0][0], Y = y + 0.5 - q3[0][1];
          if (fabs(A) < 1) continue;
          double b1 = (X * (q3[2][1] - q3[0][1]) - Y * (q3[2][0] - q3[0][0])) / A, b2 = (Y * (q3[1][0] - q3[0][0]) - X * (q3[1][1] - q3[0][1])) / A, b[3] = {1 - b1 - b2, b1, b2}, u = 0, val = 0, z = 0, mu = 1e9;
          for (int k = 0; k < 3; k++) { u += b[k] / p[k].pos[3]; val += b[k] * p[k].val[0] / p[k].pos[3]; z += b[k] * p[k].pos[2] / p[k].pos[3]; mu = fmin(mu, b[k]); }
          if (mu < -0.7 || u < 0.1) continue;   // so far outside a sliver the plane says little
          // A corner of the widened triangle past the horizon of its plane: no perspective there (vertex.c), so only the depth is judged.
          double h2[2] = {0.5, 0.5}, G[3] = {0}, iw[3] = {1 / p[0].pos[3], 1 / p[1].pos[3], 1 / p[2].pos[3]};
          for (int k = 0; k < 3; k++) { double *m1 = q3[(k + 1) % 3], *m2 = q3[(k + 2) % 3]; G[k] = (h2[0] * fabs(m2[1] - m1[1]) + h2[1] * fabs(m2[0] - m1[0])) / fabs(A); }
          int past = 0; for (int k = 0; k < 3; k++) { int k1 = (k + 1) % 3, k2 = (k + 2) % 3; past |= (1 + G[k1] + G[k2]) * iw[k] - G[k1] * iw[k1] - G[k2] * iw[k2] < 1e-3; }
          // Metal rounds corners to 1/256 pixel. In a sliver the plane is so steep that this alone moves depth and value: what it can do is allowed on top.
          double g[3] = {0}; for (int j = 0; j < 3; j++) { double gx = 0, gy = 0; for (int k = 0; k < 3; k++) { double *m1 = q3[(k + 1) % 3], *m2 = q3[(k + 2) % 3], f = iw[k] * (j == 0 ? p[k].pos[2] : j == 1 ? p[k].val[0] : 1); gx += f * (m1[1] - m2[1]) / A; gy += f * (m2[0] - m1[0]) / A; } g[j] = (fabs(gx) + fabs(gy)) / 256; }
          double zt = 0.01 + g[0], vt = 0.02 * (1 + fabs(val / u)) + (g[1] + fabs(val / u) * g[2]) / u; steep = fmax(steep, g[0]);
          if (past) { flat++; if (z > 0.01 && z < 0.99 && fabs(z - px[y][x][1]) > zt) { wrong++; if (getenv("SHOW")) printf("  depth only: n %d pixel %d %d area %.2f place %.2f u %.3f depth %.4f got %.4f rounding %.4f\n", n, x, y, A, mu, u, z, px[y][x][1], g[0]); } continue; }
          if (fabs(val / u - px[y][x][0]) > vt || (z > 0.01 && z < 0.99 && fabs(z - px[y][x][1]) > zt)) { wrong++; if (getenv("SHOW")) printf("  n %d pixel %d %d area %.2f place %.2f u %.3f value %.4f got %.4f depth %.4f got %.4f\n", n, x, y, A, mu, u, val / u, px[y][x][0], z, px[y][x][1]); }
        }
      }
      int bad = missing || extra || wrong; failed += bad;
      printf("%-22s %s: %ld pixels covered, %ld missing, %ld extra (up to %.2f px away), %ld with a wrong value or depth, %ld too close to call, %ld judged by depth only, rounding moves depth by up to %.4f\n", names[row], bad ? "FAIL" : "ok", seen, missing, extra, worst, wrong, near, flat, steep);
    }
    printf("test_conservative: %d of %d kinds failed\n", failed, KINDS);
    return failed != 0;
  }
}
