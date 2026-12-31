// SHADER_OPT_RT_NATIVE (src/gpuc/compile/rt.c): the helpers a lowered ray loop uses when only the Metal scene exists.
// A two-geometry BLAS under four instances is traced with the compiler's own helper text, and the node words a shader
// reads back after a hit are checked. Planted faults must fail the same check.
//   XN_GPU_LEASE_HELD=1 test_rt_native_gpu [DIR]    DIR/<hash>.bin: also compile both leak-plug shaders to pipelines
//   test_rt_native_gpu --compile DIR                CPU only: the same two shaders to Metal libraries, no device
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include "compile/gpuc.h"
#include "gpu_abi.h"
#include "shader.h"
void shaderBuildGpuOptions(const ShaderCompileOpts *opts, gpuOptions *gopt);   // src/gpuc/shader_bridge.c
#undef NDEBUG
#include <assert.h>

static const char kHead[] = R"(
#include <metal_stdlib>
#include <metal_raytracing>
using namespace metal;
#define XN_AI __attribute__((always_inline))   // as compile.c writes it before the helpers
struct gpuEnv { ulong user, window, views, samplers; uint nviews, nsamplers; ulong fault; uint addr_hi[2]; ulong scratch; uint dispatch[3], tag; uint group_base[3], pad1; };
#define WINDOW env
inline ulong g_host(ulong t, constant gpuEnv &w) { ulong m = t & 0xfffffffffful; return m + ((constant ulong *)w.window)[uint(m >> 30)]; }
)";
// What the leak-plug shaders do around a lowered loop, with every guest read that must not happen turned into a code.
static const char kProbe[] = R"(
struct Out { uint code, contribution, triangle, id; float t; uint candidates, pad0, pad1; };
kernel void probe(constant gpuEnv &env [[buffer(0)]], device Out *out [[buffer(1)]], constant ulong &tlas_va [[buffer(2)]],
                  uint i [[thread_position_in_grid]]) {
  Out o = {};
  uint root = g_rt_root(tlas_va | 0x30ul, 0u, env);
  if (int(root) <= 0) { o.code = 1u; out[i] = o; return; }
  const device GpuRtTlasEntry *te = g_rt_lookup(tlas_va, env);
  const device GpuRtInstMeta *ma = (const device GpuRtInstMeta *)te->inst_meta_gpu;
  RtSeen seen[2] = {};
  metal::raytracing::intersection_query<metal::raytracing::triangle_data, metal::raytracing::instancing> iq;
  float best = 64.0f;
  RtWalk w; RtCand c;
  g_rt_start(w, te, float3(float(i / 4u) * 32.0f + float(i % 4u) * 4.0f + 0.25f, 0.25f, 0.0f), float3(0, 0, 1), 0.0f, best, 0xffu, 0);
  uint inst = 0u, tri = 0u;
  while (g_rt_next(w, iq, c, false, false)) {
    uint r0, r1, r2, r3, nt, cn, in, tn, fl; uint4 mw;
    g_rt_fill_cand(c, ma, te->inst_count, (constant ulong *)env.window, 0u, 0, 0, r0, r1, r2, r3, nt, cn, in, tn, mw, fl);
    g_rt_note(seen[0], te, ma, te->inst_count, c.iid, in, tn, mw);
    o.candidates++;
    float t = as_type<float>(r0) / as_type<float>(r1);
    if (t < best) { g_rt_commit(w, iq); best = t; seen[1] = seen[0]; inst = in; tri = tn; }
  }
  if (inst == 0u) { o.code = 2u; out[i] = o; return; }
  ulong node = tlas_va + (ulong(inst >> 3) << 6);
  uint blas = 0u;
  bool ok = g_rt_word(node | 0x30ul, seen, 2u, o.id) && g_rt_word(node | 0x34ul, seen, 2u, o.contribution) && g_rt_word(node | 0x3cul, seen, 2u, blas);
  ok = ok && g_rt_word((ulong(blas) << 8) + (ulong(tri >> 3) << 6) + 0x30ul, seen, 2u, o.triangle);
  // the rest of the instance node (its index, its transform's rows) and, of a made-up triangle, vertex 2 and the packing word
  uint index = 0u, pack = 0u; uint4 row = 0u, vertex2 = 0u;
  const uint want = i / 4u, k = i % 4u;
  ok = ok && g_rt_word(node | 0x70ul, seen, 2u, index) && index == want;
  ok = ok && g_rt_words(node, seen, 2u, 4u, row) && all(as_type<float4>(row) == float4(1, 0, 0, float(want) * 32.0f));
  ok = ok && g_rt_words(node | 0x20ul, seen, 2u, 4u, row) && all(as_type<float4>(row) == float4(0, 0, 1, float(want)));
  ulong bva = ulong(blas) << 8;
  bool vx = g_rt_words(bva + (ulong(tri >> 3) << 6) + 24ul, seen, 2u, 3u, vertex2), pk = g_rt_word(bva + 0x3cul, seen, 2u, pack);
  if (want == 2u) ok = ok && !vx && !pk;   // a prebuilt structure: guest memory has the answer
  else ok = ok && vx && pk && pack == 0x007f7f7fu && all(as_type<float3>(vertex2.xyz) == float3(4.0f * float(k), 1, 2));
  uint other = 0u;
  bool leak = g_rt_word(node + 0x40ul + 0x100000ul, seen, 2u, other) || g_rt_word(0ul, seen, 2u, other);
  o.code = ok && !leak ? 3u : 4u;
  o.t = best;
  out[i] = o;
}
// Slanting rays through the same scene and a program that refuses about half of the triangles: the nearest one it takes must be the same whether it is shown every triangle on the way
// (as before) or the nearest first (g_rt_next). With "any" it must find something exactly when there is something.
struct Walked { uint want, got, any, refused, shown_all, shown; float t0, t1; uint twice, any_twice; };
static bool takes(uint iid, uint gid, uint pid, uint ray) { uint h = (iid * 7u + gid * 3u + pid + 1u) * 2654435761u + ray * 40503u; h ^= h >> 15; h *= 2246822519u; h ^= h >> 13; return (h & 1u) != 0u; }
static float rnd(thread uint &s) { s = s * 1664525u + 1013904223u; uint x = s; x ^= x >> 16; x *= 2654435761u; x ^= x >> 15; return float(x >> 8) / 16777216.0f; }
kernel void walk(constant gpuEnv &env [[buffer(0)]], device Walked *out [[buffer(1)]], constant ulong &tlas_va [[buffer(2)]], uint i [[thread_position_in_grid]]) {
  const device GpuRtTlasEntry *te = g_rt_lookup(tlas_va, env);
  uint s = i * 7919u + 17u; Walked o = {};
  float3 at = float3(rnd(s) * ((i & 3u) != 0u ? 16.0f : 112.0f), rnd(s), 0.0f), d = normalize(float3(rnd(s) * 0.2f - 0.1f, rnd(s) * 0.2f - 0.1f, 1.0f));   // most of them where instance 3 stands behind instance 0
  metal::raytracing::intersection_query<metal::raytracing::triangle_data, metal::raytracing::instancing> iq;
  metal::raytracing::intersection_params ip; ip.assume_geometry_type(metal::raytracing::geometry_type::triangle); ip.force_opacity(metal::raytracing::forced_opacity::non_opaque);
  iq.reset(metal::raytracing::ray(at, d, 0.0f, 64.0f), *(const device metal::raytracing::instance_acceleration_structure *)&te->mtl_res_id, 0xffu, ip);
  float best = 64.0f;
  while (iq.next()) {
    o.shown_all++;
    uint a = iq.get_candidate_user_instance_id(), g = iq.get_candidate_geometry_id(), p = iq.get_candidate_primitive_id(); float t = iq.get_candidate_triangle_distance();
    if (!takes(a, g, p, i)) continue;
    if (t < best) { best = t; o.want = 1u + a * 64u + g * 8u + p; iq.commit_triangle_intersection(); }
  }
  o.t0 = best; best = 64.0f;
  for (uint any = 0u; any < 3u; any++) {   // 2: any, one by one from the start
    RtWalk w; RtCand c; best = 64.0f; uint n = 0u, first = 0u;
    g_rt_start(w, te, at, d, 0.0f, 64.0f, 0xffu, 0);
    while (g_rt_next(w, iq, c, any != 0u, any == 2u)) {
      uint id = 1u + c.iid * 64u + c.gid * 8u + c.pid;
      if (n == 0u) first = id; else if (id == first) { if (any) o.any_twice = 1u; else o.twice = 1u; }
      if (n++ == 0u && !any && !takes(c.iid, c.gid, c.pid, i)) o.refused = 1u;
      if (takes(c.iid, c.gid, c.pid, i) && c.t < best) { best = c.t; g_rt_commit(w, iq); if (any) { o.any |= any; w.st = 3u; } else o.got = 1u + c.iid * 64u + c.gid * 8u + c.pid; }
    }
    if (!any) { o.t1 = best; o.shown = n; }
  }
  out[i] = o;
}
// Rays that start at the program's own nearest distance (rtNearLimit): every triangle at that distance or behind it that a ray from 0 is shown must still be shown. Half of the limits are
// the exact distance of a triangle on the ray, a quarter the number after it, a quarter anywhere.
struct Limited { uint want, got, any, exact, early0, early1; };
kernel void limit(constant gpuEnv &env [[buffer(0)]], device Limited *out [[buffer(1)]], constant ulong &tlas_va [[buffer(2)]], uint i [[thread_position_in_grid]]) {
  const device GpuRtTlasEntry *te = g_rt_lookup(tlas_va, env);
  uint s = i * 7919u + 17u; Limited o = {};
  float3 at = float3(rnd(s) * 6.0f, rnd(s), 0.0f), d = normalize(float3(rnd(s) * 0.02f - 0.01f, rnd(s) * 0.02f - 0.01f, 1.0f));
  metal::raytracing::intersection_query<metal::raytracing::triangle_data, metal::raytracing::instancing> iq;
  metal::raytracing::intersection_params ip; ip.assume_geometry_type(metal::raytracing::geometry_type::triangle); ip.force_opacity(metal::raytracing::forced_opacity::non_opaque);
  float near = rnd(s) * 24.0f; const uint kind = i & 3u;
  for (uint pass = 0u; pass < 2u; pass++) {
    iq.reset(metal::raytracing::ray(at, d, 0.0f, 64.0f), *(const device metal::raytracing::instance_acceleration_structure *)&te->mtl_res_id, 0xffu, ip);
    float best = 64.0f;
    while (iq.next()) {
      float t = iq.get_candidate_triangle_distance();
      if (pass == 0u) { if (kind != 3u && (o.exact == 0u || rnd(s) < 0.5f)) { near = kind == 2u ? as_type<float>(as_type<uint>(t) + 1u) : t; o.exact = 1u; } }
      else if (t >= near && t < best) { best = t; o.want = 1u + iq.get_candidate_user_instance_id() * 64u + iq.get_candidate_geometry_id() * 8u + iq.get_candidate_primitive_id(); }
    }
  }
  for (uint way = 0u; way < 4u; way++) {   // the nearest from the limit, any from the limit, any from 0, any from the limit one by one
    RtWalk w; RtCand c; float best = 64.0f;
    g_rt_start(w, te, at, d, way == 2u ? 0.0f : near, 64.0f, 0xffu, 0);
    while (g_rt_next(w, iq, c, way != 0u, way == 3u)) {
      if (c.t < near) { if (way == 1u) o.early1++; if (way == 2u) o.early0++; continue; }
      if (c.t < best) { best = c.t; g_rt_commit(w, iq); if (way == 0u) o.got = 1u + c.iid * 64u + c.gid * 8u + c.pid; else { if (way == 1u) o.any |= 1u; if (way == 3u) o.any |= 2u; w.st = 3u; } }
    }
  }
  out[i] = o;
}
// g_rt_hit is only told a guess: which kind of node, which word, which entry. Whatever it is told, when it answers it must answer what g_rt_words does. Made-up entries whose nodes lie so
// close that one entry's words are often another's too: instance nodes 64 bytes apart (128 long), triangles in the middle of them.
struct Guessed { uint wrong, hit, hit_keep, words, hidden, read; };
kernel void guess(constant gpuEnv &env [[buffer(0)]], device Guessed *out [[buffer(1)]], constant ulong *in [[buffer(2)]], uint i [[thread_position_in_grid]]) {
  const device GpuRtInstMeta *ma = (const device GpuRtInstMeta *)in[1];
  uint r = i * 7919u + 17u; Guessed o = {};
  RtSeen s[3] = {};
  for (uint e = 0u; e < 3u; e++) {
    uint iid = uint(rnd(r) * 4.0f), at = uint(rnd(r) * 4.0f);
    if (rnd(r) < 0.1f) continue;   // an empty entry
    const device GpuRtInstMeta &im = ma[iid];
    s[e].inst = (in[0] + (ulong(uint(rnd(r) * 5.0f)) << 6) + 0x30ul) & 0xfffffffffful; s[e].tri = ((ulong(im.blas_base_shr8) << 8) + (ulong(at + 1u) << 6) + 0x30ul) & 0xfffffffffful;
    s[e].triw = uint4(i, e, at, iid) * 2654435761u; s[e].im = &im; s[e].rows = in[2]; s[e].iid = iid; s[e].at = at;
  }
  uint e = uint(rnd(r) * 3.0f), words = 1u + uint(rnd(r) * 4.0f), sees = uint(rnd(r) * 8.0f), keep = uint(rnd(r) * 3.0f);
  bool tri = rnd(r) < 0.5f, near = rnd(r) < 0.9f;
  uint k = !tri && words == 1u && rnd(r) < 0.3f ? 28u : 12u + uint(rnd(r) * float(5u - words)), place = k;
  if (tri && words == 1u && rnd(r) < 0.4f) k = 16u;   // which word is told by the address alone
  ulong va = near ? (rnd(r) < 0.8f == tri ? s[e].tri : s[e].inst) + 4ul * (place - 12u) : in[0] + 4ul * uint(rnd(r) * 160.0f);
  if (rnd(r) < 0.1f) va |= 0xabcdul << 40;       // bits the guest's addresses don't have
  if (rnd(r) < 0.1f) va += 1ul + (i & 1u);       // not on a word
  uint4 a = 0u, b = 0u;
  bool h = g_rt_hit(va, s, keep, sees, tri, k, words, a), w = g_rt_words(va, s, 3u, words, b, sees);
  o.hit = h; o.words = w; o.hit_keep = h && a.x != 0u && !((sees & 1u) != 0u && s[0].inst != 0ul && (va & 0xfffffffffcul) == (tri ? s[0].tri : s[0].inst) + 4ul * (place - 12u));
  o.hidden = !h && keep != 0u && (sees >> keep & 1u) != 0u && s[keep].inst != 0ul && (va & 0xfffffffffcul) == (tri ? s[keep].tri : s[keep].inst) + 4ul * (place - 12u);
  if (h) for (uint q = 0u; q < words; q++) o.wrong |= !w || a[q] != b[q];
  if (w && words == 1u) { o.read = 1u; o.wrong |= g_rt_read(va, s, 3u, sees, env) != b.x; }
  out[i] = o;
}
)";
typedef struct { uint32_t wrong, hit, hit_keep, words, hidden, read; } Guessed;
typedef struct { uint32_t want, got, any, refused, shown_all, shown; float t0, t1; uint32_t twice, any_twice; } Walked;
typedef struct { uint32_t want, got, any, exact, early0, early1; } Limited;
typedef struct { uint32_t code, contribution, triangle, id; float t; uint32_t candidates, pad[2]; } Out;

static id<MTLDevice> dev;
static id<MTLCommandQueue> queue;
static NSMutableArray *live;
static id<MTLBuffer> buffer(size_t n) {
  id<MTLBuffer> b = [dev newBufferWithLength:n options:MTLResourceStorageModeShared];
  assert(b);
  [live addObject:b];
  return b;
}
static id<MTLAccelerationStructure> build(MTLAccelerationStructureDescriptor *d) {
  MTLAccelerationStructureSizes s = [dev accelerationStructureSizesWithDescriptor:d];
  id<MTLAccelerationStructure> as = [dev newAccelerationStructureWithSize:s.accelerationStructureSize];
  id<MTLBuffer> scratch = buffer(MAX(s.buildScratchBufferSize, 256u));
  id<MTLCommandBuffer> cb = [queue commandBuffer];
  id<MTLAccelerationStructureCommandEncoder> e = [cb accelerationStructureCommandEncoder];
  for (id<MTLResource> r in live) [e useResource:r usage:MTLResourceUsageRead];
  [e buildAccelerationStructure:as descriptor:d scratchBuffer:scratch scratchBufferOffset:0];
  [e endEncoding];
  [cb commit];
  [cb waitUntilCompleted];
  assert(!cb.error);
  [live addObject:as];
  return as;
}

enum { INSTANCES = 4, RAYS = 16, SPLIT = 2 };
#define TLAS_VA 0xc123456700ull
#define BLAS_VA 0xc200000000ull
// Rays 0..11 reach instances 0..2; instance 3 lies behind instance 0, so those rays see two candidates in either order.
// hidden: the instance the engine could not resolve (4: none). Its rays find nothing; every other hit stays.
static int check(const Out *o, uint32_t hidden, int verbose) {
  static const uint32_t geometry[4] = {5, 5, 9, 9}, primitive[4] = {10, 11, 3, 4};
  int bad = 0;
  for (uint32_t i = 0; i < RAYS; i++) {
    const uint32_t inst = i / 4, tri = i % 4;
    int ok = inst == 3 || inst == hidden ? o[i].code == 2u
                       : o[i].code == 3u && o[i].contribution == ((0x40u << 24) | (100u + inst)) && o[i].id == ((0xffu << 24) | (7u + inst)) &&
                         o[i].triangle == (inst == 2 ? 0xabc00u + tri : (geometry[tri] << 8) | (tri < SPLIT)) && o[i].t == 2.0f + (float)inst &&
                         o[i].candidates >= 1u;
    (void)primitive;
    if (!ok && verbose)
      fprintf(stderr, "ray %u: code %u contribution %x id %x triangle %x t %g candidates %u\n", i, o[i].code, o[i].contribution, o[i].id, o[i].triangle, o[i].t, o[i].candidates);
    bad += !ok;
  }
  return bad;
}

static const char kFields[] = R"(
// A hit's companion (rt_words.c RtHit) against the look-up in a table with this one hit. Where the hit's two nodes lie over one another the two may differ, as the companion asks the kind of node
// the address is made of first: those are only counted. hidden: more than one word, or one that isn't told by the address alone.
kernel void fields(constant gpuEnv &env [[buffer(0)]], device Guessed *out [[buffer(1)]], constant ulong *in [[buffer(2)]], uint i [[thread_position_in_grid]]) {
  const device GpuRtInstMeta *ma = (const device GpuRtInstMeta *)in[1];
  uint r = i * 7919u + 17u; Guessed o = {};
  uint iid = uint(rnd(r) * 4.0f), at = uint(rnd(r) * 4.0f), way = uint(rnd(r) * 4.0f), words = way == 3u ? 1u : 1u + uint(rnd(r) * 4.0f);
  const device GpuRtInstMeta &im = ma[iid];
  GpuRtTlasEntry tl = {}; tl.guest_va = in[0]; tl.pad = in[2];
  uint inst = (uint(rnd(r) * 5.0f) << 3) | 6u, tri = (at + 1u) << 3; uint4 mw = uint4(i, 1u, at, iid) * 2654435761u;
  RtSeen s[1] = {}; RtHit h = {};
  s[0].inst = (in[0] + (ulong(inst >> 3) << 6) + 0x30ul) & 0xfffffffffful; s[0].tri = ((ulong(im.blas_base_shr8) << 8) + (ulong(tri >> 3) << 6) + 0x30ul) & 0xfffffffffful;
  s[0].triw = mw; s[0].im = &im; s[0].rows = in[2]; s[0].iid = iid; s[0].at = at;
  h.inst = s[0].inst - 0x30ul; h.tri = s[0].tri - 0x30ul; h.triw = mw; h.iid = iid; h.im = &im; h.rows = in[2]; h.at = at;
  uint k = way == 1u && words == 1u && rnd(r) < 0.3f ? 28u : 12u + uint(rnd(r) * float(5u - words));
  bool kind = way == 0u ? rnd(r) < 0.5f : way != 1u;
  ulong va = (kind ? h.tri : h.inst) + 4ul * (way == 0u || rnd(r) < 0.2f ? uint(rnd(r) * 40.0f) : k);
  if (way == 0u && rnd(r) < 0.1f) va = (ulong(im.blas_base_shr8) << 8) + 0x3cul;
  if (rnd(r) < 0.1f) va |= 0xabcdul << 40;
  if (rnd(r) < 0.1f) va += 1ul + (i & 1u);
  uint4 a = 0u, b = 0u;
  bool g = way == 0u ? g_rt_field(h, va, words, kind, a) : way == 1u ? g_rt_inst(h, va, k, words, a) : way == 2u ? g_rt_tri(h, va, k, words, a) : g_rt_tri1(h, va, a), w = g_rt_words(va, s, 1u, words, b);
  ulong z = va & 0xfffffffffcul, y = z + 4ul * (words - 1u); bool over = (z - h.inst < 0x80ul || y - h.inst < 0x80ul) && (z - h.tri < 0x40ul || y - h.tri < 0x40ul);
  o.hit = g; o.words = w; o.hidden = g && (words > 1u || way == 0u); o.read = g && way == 3u; o.hit_keep = over;
  if (!over) { if (g) for (uint q = 0u; q < words; q++) o.wrong |= !w || a[q] != b[q]; else o.wrong = w && (way == 0u || way == 3u || z == (kind ? h.tri : h.inst) + 4ul * k); }
  if (o.wrong) o.wrong = 1u | way << 1 | uint(g) << 3 | uint(w) << 4 | (words - 1u) << 5 | uint(kind) << 7 | (kind ? uint(z - h.tri) & 255u : uint(z - h.inst) & 255u) << 8 | iid << 16 | at << 20;
  out[i] = o;
}
)";
static const char kFieldsFew[] = R"(
// A hit's companion (rt_words.c RtHit) against the look-up in a table with this one hit. Where the hit's two nodes lie over one another the two may differ, as the companion asks the kind of node
// the address is made of first: those are only counted. hidden: more than one word, or one that isn't told by the address alone. A real node's words are the guest's own: the companion must leave them.
kernel void fields(constant gpuEnv &env [[buffer(0)]], device Guessed *out [[buffer(1)]], constant ulong *in [[buffer(2)]], uint i [[thread_position_in_grid]]) {
  const device GpuRtTlasEntry *te = &((const device GpuRtTable *)env.scratch)->tlas[2];
  const device GpuRtInstMeta *ma = (const device GpuRtInstMeta *)in[1];
  uint r = i * 7919u + 17u; Guessed o = {};
  uint iid = uint(rnd(r) * 4.0f), at = uint(rnd(r) * 4.0f), way = uint(rnd(r) * 4.0f), words = way == 3u ? 1u : 1u + uint(rnd(r) * 4.0f);
  const device GpuRtInstMeta &im = ma[iid];
  uint gid = at < im.blas_geom_count ? 0u : 1u, pid = gid != 0u ? at - im.blas_geom_count : at, p = ((const device uint *)im.blas_prim_ptrs)[at];
  bool made = (p & 0x80000000u) != 0u;
  uint inst = im.inst_node_ptr == 0xffffffffu ? ((2u * iid + 2u) << 3) | 6u : im.inst_node_ptr, tri = made ? (at + 1u) << 3 : p;
  uint4 mw = made ? uint4((((p >> 17) & 0x3fffu) << 8) | (gid == 0u ? 1u : 0u), p & 0x1ffffu, p & 0x1ffffu, 0x09090909u) : uint4(7u);
  RtSeen s[1] = {}; RtHit h = g_rt_hitof(te, ma, te->inst_count, iid, gid, pid);
  ulong hinst = (in[0] + (ulong(inst >> 3) << 6)) & 0xfffffffffful, htri = ((ulong(im.blas_base_shr8) << 8) + (ulong(tri >> 3) << 6)) & 0xfffffffffful;
  s[0].inst = (hinst + 0x30ul) & 0xfffffffffful; s[0].tri = (htri + 0x30ul) & 0xfffffffffful;
  s[0].triw = mw; s[0].im = &im; s[0].rows = in[2]; s[0].iid = iid; s[0].at = at;
  uint k = way == 1u && words == 1u && rnd(r) < 0.3f ? 28u : 12u + uint(rnd(r) * float(5u - words));
  bool kind = way == 0u ? rnd(r) < 0.5f : way != 1u;
  ulong va = (kind ? htri : hinst) + 4ul * (way == 0u || rnd(r) < 0.2f ? uint(rnd(r) * 40.0f) : k);
  if (way == 0u && rnd(r) < 0.1f) va = (ulong(im.blas_base_shr8) << 8) + 0x3cul;
  if (rnd(r) < 0.1f) va |= 0xabcdul << 40;
  if (rnd(r) < 0.1f) va += 1ul + (i & 1u);
  uint4 a = 0u, b = 0u;
  bool g = way == 0u ? g_rt_field(h, va, words, kind, a) : way == 1u ? g_rt_inst(h, va, k, words, a) : way == 2u ? g_rt_tri(h, va, k, words, a) : g_rt_tri1(h, va, a), w = g_rt_words(va, s, 1u, words, b);
  ulong z = va & 0xfffffffffcul, y = z + 4ul * (words - 1u); bool over = (z - hinst < 0x80ul || y - hinst < 0x80ul) && (z - htri < 0x40ul || y - htri < 0x40ul);
  bool real = !made && (z - htri < 0x40ul || y - htri < 0x40ul);
  o.hit = g; o.words = w; o.hidden = g && (words > 1u || way == 0u); o.read = g && way == 3u; o.hit_keep = over;
  if (real && !over) o.wrong = g;
  else if (!over) { if (g) for (uint q = 0u; q < words; q++) o.wrong |= !w || a[q] != b[q]; else o.wrong = w && (way == 0u || way == 3u || z == (kind ? htri : hinst) + 4ul * k); }
  if (o.wrong) o.wrong = 1u | way << 1 | uint(g) << 3 | uint(w) << 4 | (words - 1u) << 5 | uint(kind) << 7 | (kind ? uint(z - htri) & 255u : uint(z - hinst) & 255u) << 8 | iid << 16 | at << 20;
  out[i] = o;
}
)";
static int few;   // the hit as five numbers
static const char *planted[2];   // a line of the helpers and what a test puts in its place
static id<MTLComputePipelineState> pipeline(NSString *name, int validOnly) {
  C *c = calloc(1, sizeof *c);
  Text t = {0};
  assert(c);
  c->rtNative = 1; c->rtBranch = 1;   // the search apart from the way on (rt_more.c); without it the same lines stand in one function
  if (setjmp(c->fail)) { fprintf(stderr, "refused: %s\n", c->why); abort(); }
  textAdd(&t, "%s", kHead);
  rtEmitHelpers(c, &t);
  textAdd(&t, "%s", few ? gpucRtHitFew : gpucRtHit);   // beside the table, which a text with companions leaves out
  textAdd(&t, "%s%s", kProbe, few ? kFieldsFew : kFields);
  char *f = strstr(t.p, "flags & 2u)");
  assert(f && !strstr(f + 1, "flags & 2u)") && !strstr(t.p, "flags & 1u)"));
  if (validOnly) f[8] = '1';   // the test before the fix, still right for a shader with a complete guest structure
  NSError *err = nil;
  NSString *text = @(t.p);
  if (planted[0]) { assert(strstr(t.p, planted[0])); text = [text stringByReplacingOccurrencesOfString:@(planted[0]) withString:@(planted[1])]; }
  id<MTLLibrary> lib = [dev newLibraryWithSource:text options:nil error:&err];
  if (!lib) NSLog(@"%@", err);
  assert(lib);
  id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:name] error:&err];
  assert(pso);
  free(t.p); free(c);
  return pso;
}
static id<MTLComputePipelineState> probe(int validOnly) { return pipeline(@"probe", validOnly); }

static void dispatch(id<MTLComputePipelineState> pso, const GpuEnv *env, id<MTLBuffer> out, const void *in, size_t nin, NSUInteger n) {
  id<MTLCommandBuffer> cb = [queue commandBuffer];
  id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
  for (id<MTLResource> r in live) [e useResource:r usage:MTLResourceUsageRead];
  [e setComputePipelineState:pso];
  [e setBytes:env length:sizeof *env atIndex:0]; [e setBuffer:out offset:0 atIndex:1]; if (in) [e setBytes:in length:nin atIndex:2];
  [e dispatchThreadgroups:MTLSizeMake(n / 32, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
  [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
  assert(!cb.error);
}
static int guessed(NSString *way, const GpuEnv *env, const uint64_t in[3], int verbose) {
  enum { N = 1 << 20 };
  static id<MTLBuffer> b; if (!b) b = [dev newBufferWithLength:N * sizeof(Guessed) options:MTLResourceStorageModeShared];
  dispatch(pipeline(way, 0), env, b, in, 24, N);
  const Guessed *g = b.contents;
  int wrong = 0, hit = 0, keep = 0, words = 0, hidden = 0, reads = 0;
  for (int i = 0; i < N; i++) { wrong += g[i].wrong != 0; hit += g[i].hit; keep += g[i].hit_keep; words += g[i].words; hidden += g[i].hidden; reads += g[i].read; }
  if (verbose && wrong) for (int i = 0, n = 0; i < N && n < 24; i++) if (g[i].wrong) { const uint32_t x = g[i].wrong; n++; printf("wrong %d: way %u hit %u table %u words %u tri %u byte 0x%x iid %u at %u\n", i, x >> 1 & 3, x >> 3 & 1, x >> 4 & 1, (x >> 5 & 3) + 1, x >> 7 & 1, x >> 8 & 255, x >> 16 & 15, x >> 20 & 15); }
  if (verbose) printf("%d guesses: %d answered by the guess (%d by the kept hit), %d by the look-up, %d kept hits given back, %d single reads; %d wrong\n", N, hit, keep, words, hidden, reads, wrong);
  if (verbose) assert(hit > 1000 && keep > 1000 && hidden > 1000 && reads > 1000);
  return wrong;
}
static void helpers(void) {
  __block id<MTLComputePipelineState> pso = probe(0);
  id<MTLComputePipelineState> now = pso, before = probe(1);

  id<MTLBuffer> verts = buffer(4 * 36);
  float *v = verts.contents;
  for (int k = 0; k < 4; k++) {
    const float x = 4.0f * (float)k, tri[9] = {x, 0, 2, x + 1, 0, 2, x, 1, 2};
    memcpy(v + 9 * k, tri, sizeof tri);
  }
  NSMutableArray *geo = [NSMutableArray new];
  for (int g = 0; g < 2; g++) {
    MTLAccelerationStructureTriangleGeometryDescriptor *d = [MTLAccelerationStructureTriangleGeometryDescriptor descriptor];
    d.vertexBuffer = verts; d.vertexBufferOffset = (NSUInteger)g * SPLIT * 36; d.vertexStride = 12; d.triangleCount = 2; d.opaque = g == 0;
    [geo addObject:d];
  }
  MTLPrimitiveAccelerationStructureDescriptor *pd = [MTLPrimitiveAccelerationStructureDescriptor descriptor];
  pd.geometryDescriptors = geo;
  id<MTLAccelerationStructure> blas = build(pd);
  id<MTLBuffer> inst = buffer(INSTANCES * sizeof(MTLAccelerationStructureUserIDInstanceDescriptor));
  MTLAccelerationStructureUserIDInstanceDescriptor *di = inst.contents;
  for (int k = 0; k < INSTANCES; k++) {
    di[k] = (MTLAccelerationStructureUserIDInstanceDescriptor){.mask = 0xff, .userID = (uint32_t)k};
    for (int a = 0; a < 3; a++) di[k].transformationMatrix.columns[a].elements[a] = 1.0f;
    di[k].transformationMatrix.columns[3] = MTLPackedFloat3Make(k == 3 ? 0.0f : 32.0f * (float)k, 0, k == 3 ? 20.0f : (float)k);
  }
  MTLInstanceAccelerationStructureDescriptor *td = [MTLInstanceAccelerationStructureDescriptor descriptor];
  td.instancedAccelerationStructures = @[blas]; td.instanceCount = INSTANCES; td.instanceDescriptorBuffer = inst;
  td.instanceDescriptorType = MTLAccelerationStructureInstanceDescriptorTypeUserID; td.instanceDescriptorStride = sizeof(MTLAccelerationStructureUserIDInstanceDescriptor);
  id<MTLAccelerationStructure> tlas = build(td);
  di[1].mask = 0;   // what rt_registry_instances writes for an instance it cannot resolve
  id<MTLAccelerationStructure> partial = build(td);

  id<MTLBuffer> map = buffer(16), nodes = buffer(4096), nodeMap = buffer(16), window = buffer(1024 * 8), meta = buffer(INSTANCES * sizeof(GpuRtInstMeta));
  id<MTLBuffer> table = buffer(sizeof(GpuRtTable)), out = buffer(RAYS * sizeof(Out));
  static const uint32_t good[4] = {0x80000000u | 5u << 17 | 10u, 0x80000000u | 5u << 17 | 11u, 0x80000000u | 9u << 17 | 3u, 0x80000000u | 9u << 17 | 4u};
  memcpy(map.contents, good, 16);
  // Instance 2's structure came from a prebuilt one: its map holds real node pointers and its nodes are in guest memory.
  for (uint32_t k = 0; k < 4; k++) {
    ((uint32_t *)nodeMap.contents)[k] = (3u + 2u * k) << 3;
    uint32_t *n = (uint32_t *)nodes.contents + (3u + 2u * k) * 16u + 12u;
    n[0] = 0xabc00u + k; n[1] = n[2] = k; n[3] = 0x09090909u;
  }
  const uint64_t nodeVa = BLAS_VA + 0x40000000ull;
  ((uint64_t *)window.contents)[nodeVa >> 30] = nodes.gpuAddress - nodeVa;
  GpuRtInstMeta *m = meta.contents;
  for (uint32_t k = 0; k < INSTANCES; k++)
    m[k] = (GpuRtInstMeta){.inst_node_ptr = 0xffffffffu, .word0 = (0xffu << 24) | (7u + k), .word1 = (0x40u << 24) | (100u + k),
                           .blas_base_shr8 = (uint32_t)((k == 2 ? nodeVa : BLAS_VA) >> 8), .blas_prim_ptrs = k == 2 ? nodeMap.gpuAddress : map.gpuAddress,
                           .blas_geom_bases = verts.gpuAddress, .blas_geom_count = SPLIT, .blas_total_tris = 4, .pad = 3};
  id<MTLBuffer> rows = buffer(INSTANCES * 48);
  for (int k = 0; k < INSTANCES; k++)
    for (int r = 0; r < 3; r++) for (int a = 0; a < 4; a++) ((float *)rows.contents)[12 * k + 4 * r + a] = di[k].transformationMatrix.columns[a].elements[r];
  GpuRtTable *tab = table.contents;
  tab->count = 2; tab->enabled = 1;
  tab->tlas[1] = (GpuRtTlasEntry){.guest_va = TLAS_VA, .mtl_res_id = tlas.gpuResourceID._impl, .inst_meta_gpu = meta.gpuAddress, .inst_count = INSTANCES, .flags = XN_RT_TLAS_VALID | XN_RT_TLAS_HAS_META, .rows_gpu = rows.gpuAddress};
  GpuEnv env = {.window = window.gpuAddress};
  *(uint64_t *)((char *)&env + offsetof(gpuEnv, reserved)) = table.gpuAddress;
  const uint64_t va = TLAS_VA;
  __block uint32_t hidden = 4;
  int (^run)(int) = ^(int verbose) {
    memset(out.contents, 0, out.length);
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
    for (id<MTLResource> r in live) [e useResource:r usage:MTLResourceUsageRead];
    [e setComputePipelineState:pso];
    [e setBytes:&env length:sizeof env atIndex:0];
    [e setBuffer:out offset:0 atIndex:1];
    [e setBytes:&va length:8 atIndex:2];
    [e dispatchThreads:MTLSizeMake(RAYS, 1, 1) threadsPerThreadgroup:MTLSizeMake(RAYS, 1, 1)];
    [e endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.error) NSLog(@"%@", cb.error);
    assert(!cb.error);
    return check(out.contents, hidden, verbose);
  };
  assert(run(1) == 0);
  {
    enum { N = 1 << 20 };
    id<MTLBuffer> ways = buffer(N * sizeof(Walked));
    __block long bad = 0, hits = 0, refused = 0, behind = 0, twice = 0, shown = 0;
    void (^walk)(int) = ^(int verbose) {
      bad = hits = refused = behind = twice = shown = 0;
      dispatch(pipeline(@"walk", 0), &env, ways, &va, 8, N);
      const Walked *w = ways.contents;
      for (int i = 0; i < N; i++) {
        hits += w[i].want != 0; refused += w[i].refused; behind += w[i].refused && w[i].want; twice += w[i].twice + w[i].any_twice; shown += w[i].shown;
        if (w[i].want != w[i].got || w[i].t0 != w[i].t1 || w[i].any != (w[i].want ? 3u : 0u)) { if (bad++ < 5 && verbose) fprintf(stderr, "ray %d: want %u at %g, got %u at %g, any %u, refused %u\n", i, w[i].want, w[i].t0, w[i].got, w[i].t1, w[i].any, w[i].refused); }
      }
      printf("%d rays: %ld hits, the nearest refused %ld times, %ld of them with a hit behind it, %ld triangles shown, %ld refused ones shown twice, %ld wrong\n", N, hits, refused, behind, shown, twice, bad);
    };
    walk(1);
    assert(!bad && !twice && hits > 100 && behind > 200);
    // Without the comparison the refused triangle comes back; with one that forgets the object, the same triangle of another object is lost.
    planted[0] = "== w.no)"; planted[1] = "== w.no + 1u)"; walk(0); assert(!bad && twice > 1000);
    planted[0] = "while (!each && all(uint3(iq.get_candidate_user_instance_id()"; planted[1] = "while (!each && all(uint3(w.no.x"; walk(0); assert(bad > 0);
    planted[0] = NULL;
  }
  {
    enum { N = 1 << 20 };
    id<MTLBuffer> b = buffer(N * sizeof(Limited));
    for (int fault = 0; fault < 2; fault++) {
      if (fault) { planted[0] = "lo * 0.999999f"; planted[1] = "lo * 1.000001f"; }
      dispatch(pipeline(@"limit", 0), &env, b, &va, 8, N);
      const Limited *l = b.contents;
      long bad = 0, hits = 0, exact = 0, early0 = 0, early1 = 0;
      for (int i = 0; i < N; i++) { hits += l[i].want != 0; exact += l[i].exact; early0 += l[i].early0; early1 += l[i].early1; bad += l[i].want != l[i].got || l[i].any != (l[i].want ? 3u : 0u); }
      printf("%d rays from the program's limit%s: %ld hits, %ld limits at a triangle's distance, refused as too near %ld from 0 and %ld from the limit, %ld wrong\n", N, fault ? " (planted: starts a little behind it)" : "", hits, exact, early0, early1, bad);
      assert(fault ? bad > 1000 : !bad && hits > 1000 && early1 < early0);
    }
    planted[0] = NULL;
  }
  {
    // Metas for the guesses: triangles between the instance nodes, beside them, and far away; all but the third with made-up nodes.
    id<MTLBuffer> close = buffer(4 * sizeof(GpuRtInstMeta));
    static const uint64_t base[4] = {TLAS_VA, TLAS_VA + 0x100, BLAS_VA, TLAS_VA};
    for (int k = 0; k < 4; k++) { ((GpuRtInstMeta *)close.contents)[k] = m[k]; ((GpuRtInstMeta *)close.contents)[k].blas_base_shr8 = (uint32_t)(base[k] >> 8); }
    const uint64_t in[3] = {TLAS_VA, close.gpuAddress, rows.gpuAddress};
    assert(guessed(@"guess", &env, in, 1) == 0);
    // Without the look at the entries before the kept one, and without the look at its own instance node, wrong answers must appear.
    planted[0] = "if (j != 0u && !g_rt_clear("; planted[1] = "if (false && !g_rt_clear("; assert(guessed(@"guess", &env, in, 0) > 100);
    planted[0] = "if (tri && (a - (s[i].inst"; planted[1] = "if (false && (a - (s[i].inst"; assert(guessed(@"guess", &env, in, 0) > 100);
    planted[0] = "&& !(a <= h && h <= z)"; planted[1] = ""; assert(guessed(@"guess", &env, in, 0) > 10);
    planted[0] = NULL;
    puts("PASS hit guesses: every answer the look-up's; 3 planted faults seen");
    {
    assert(guessed(@"fields", &env, in, 1) == 0);
    static const char *const plant[][2] = {{"q == 13u ? h.im->word1", "q == 13u ? h.im->word0"}, {"h.triw[(k + w) & 3u]", "h.triw[k & 3u]"}, {"9u * h.at + k", "9u * h.at + k + 1u"}, {"12u * h.iid + k", "12u * h.iid"},
      {"d < 16ul", "d < 20ul"}, {"(ulong(h.im->blas_base_shr8) << 8) + 0x3cul", "(ulong(h.im->blas_base_shr8) << 8) + 0x38ul"}, {"!= h.inst + 4ul * k", "!= h.inst + 4ul * (k & ~1u)"}, {"va &= 0xfffffffffcul;\n  if (h.im", "if (h.im"}};
    for (size_t k = 0; k < sizeof plant / sizeof *plant; k++) { planted[0] = plant[k][0]; planted[1] = plant[k][1]; const int n = guessed(@"fields", &env, in, 0); if (n < 100) { printf("FAIL planted fault %zu seen %d times\n", k, n); abort(); } }
    planted[0] = NULL;
    puts("PASS a hit's companion: every answer the look-up's; 8 planted faults seen");
    }
    few = 1;
    {
    tab->tlas[2] = (GpuRtTlasEntry){.guest_va = TLAS_VA, .inst_meta_gpu = close.gpuAddress, .inst_count = INSTANCES, .rows_gpu = rows.gpuAddress};
    assert(guessed(@"fields", &env, in, 1) == 0);
    static const char *const plant[][2] = {{"k == 13u ? im.word1", "k == 13u ? im.word0"}, {"v[w] = t[(k + w) & 3u]", "v[w] = t[k & 3u]"}, {"9u * g_rt_at(h) + k", "9u * g_rt_at(h) + k + 1u"}, {"12u * h.iid + k", "12u * h.iid"},
      {"d < 16ul", "d < 20ul"}, {"(ulong(g_rt_im(h).blas_base_shr8) << 8) + 0x3cul", "(ulong(g_rt_im(h).blas_base_shr8) << 8) + 0x38ul"}, {"!= g_rt_iat(h) + 4ul * k", "!= g_rt_iat(h) + 4ul * (k & ~1u)"}, {"va &= 0xfffffffffcul;\n  if (h.te", "if (h.te"},
      {"(h.gid != 0u ? g_rt_im(h).blas_geom_count : 0u) + h.pid", "h.pid"}, {"h.gid == 0u && (g_rt_im(h).pad", "(g_rt_im(h).pad"}, {"if (p >= 8u && (p & 0x80000000u) == 0u) return false;", ""}};
    for (size_t k = 0; k < sizeof plant / sizeof *plant; k++) { planted[0] = plant[k][0]; planted[1] = plant[k][1]; const int n = guessed(@"fields", &env, in, 0); if (n < 100) { printf("FAIL planted fault %zu seen %d times\n", k, n); abort(); } }
    planted[0] = NULL;
    puts("PASS a hit as five numbers: every answer the look-up's; 11 planted faults seen");
    }
    few = 0;
  }
  // Planted faults: each must be seen.
  m[0].blas_geom_count = 1; assert(run(0) > 0); m[0].blas_geom_count = SPLIT;
  m[1].word1++; assert(run(0) > 0); m[1].word1--;
  ((uint32_t *)map.contents)[2] ^= 1u << 17; assert(run(0) > 0); memcpy(map.contents, good, 16);
  ((uint32_t *)nodes.contents)[(3u + 2u) * 16u + 12u]++; assert(run(0) > 0); ((uint32_t *)nodes.contents)[(3u + 2u) * 16u + 12u]--;
  // A structure the Metal table does not know keeps its zero root: the shader skips the trace, as it does today.
  tab->tlas[1].guest_va += 0x100; assert(run(0) == RAYS && ((Out *)out.contents)[0].code == 1u); tab->tlas[1].guest_va -= 0x100;
  tab->enabled = 0; assert(run(0) == RAYS && ((Out *)out.contents)[0].code == 1u); tab->enabled = 1;
  assert(run(1) == 0);
  // The engine's flag values: 3 above, 0 after an invalidation, 6 with one instance missing.
  tab->tlas[1].flags = 0; assert(run(0) == RAYS && ((Out *)out.contents)[0].code == 1u);
  const GpuRtInstMeta whole = m[1];
  tab->tlas[1].flags = XN_RT_TLAS_HAS_META | XN_RT_TLAS_MISSING_BLAS; tab->tlas[1].mtl_res_id = partial.gpuResourceID._impl;
  m[1] = (GpuRtInstMeta){0}; hidden = 1;
  assert(run(1) == 0);
  pso = before; assert(run(0) == RAYS && ((Out *)out.contents)[0].code == 1u); pso = now;
  tab->tlas[1].flags = 3; tab->tlas[1].mtl_res_id = tlas.gpuResourceID._impl; m[1] = whole; hidden = 4;
  assert(run(1) == 0);
  pso = before; assert(run(1) == 0); pso = now;
  puts("PASS scene flags: 3 traces, 0 skips, 6 loses only the missing instance (the old test lost all 16 rays)");
  puts("PASS native ray helpers: 16 rays, two geometries, overlapping instances, prebuilt nodes; 4 planted faults and 2 unknown structures seen");
}

static void leakPlug(const char *dir, const char *hash) {
  NSData *bin = [NSData dataWithContentsOfFile:[NSString stringWithFormat:@"%s/%s.bin", dir, hash]];
  assert(bin);
  gpuProgram p;
  char why[160] = "";
  assert(gpuOpen(bin.bytes, bin.length, &p, why) == GPU_OK);
  for (uint32_t native = 0; native < 2; native++) {
    ShaderCompileOpts so = {.flags = SHADER_OPT_ENGINE_ABI | SHADER_OPT_FAST_MATH | SHADER_OPT_NO_MSC | SHADER_OPT_NATIVE_BIND | (native ? SHADER_OPT_RT_NATIVE : 0u)};
    gpuOptions o;
    shaderBuildGpuOptions(&so, &o);
    gpuResult r;
    uint8_t key[32]; char *text = NULL; size_t n = 0;
    assert(gpuMetalKey(&p, &o, &r, key, NULL, &text, &n) == GPU_OK);
    assert(!native || strstr(text, "intersection_query"));   // the game runs with XNATIVE_GPUC2=1, whose text has the guest's walk
    free(text); gpuFree(&r);
    if (gpuCompile(&p, &o, &r) != GPU_OK) { fprintf(stderr, "%s: %s\n", hash, r.why); abort(); }
    assert(r.bytes > 4 && !memcmp(r.lib, "MTLB", 4));
    if (!dev) { printf("PASS %s %s: %zu byte library\n", hash, native ? "native" : "stock", r.bytes); gpuFree(&r); continue; }
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithData:dispatch_data_create(r.lib, r.bytes, NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT) error:&err];
    assert(lib);
    id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"main0"] error:&err];
    if (!pso) NSLog(@"%@", err);
    assert(pso && pso.threadExecutionWidth == 32);
    printf("PASS %s %s: %zu bytes, %lu threads per group\n", hash, native ? "native" : "stock", r.bytes, (unsigned long)pso.maxTotalThreadsPerThreadgroup);
    gpuFree(&r);
  }
  gpuClose(&p);
}

int main(int argc, char **argv) { @autoreleasepool {
  setenv("XNATIVE_GPUC2", "1", 1);
  if (argc > 2 && !strcmp(argv[1], "--compile")) { leakPlug(argv[2], "6fe22a37ef3c5b18"); leakPlug(argv[2], "491a830291ac648d"); return 0; }
  if (!getenv("XN_GPU_LEASE_HELD")) return 2;
  dev = MTLCreateSystemDefaultDevice();
  assert(dev.supportsRaytracing);
  queue = [dev newCommandQueue];
  live = [NSMutableArray new];
  helpers();
  if (argc > 1) { leakPlug(argv[1], "6fe22a37ef3c5b18"); leakPlug(argv[1], "491a830291ac648d"); }
  return 0;
}}
