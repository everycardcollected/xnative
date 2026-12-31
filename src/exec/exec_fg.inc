// Built only for frame generation. Safe math keeps NaN and Inf tests meaningful.
static const char exec_fg_kernels[] = R"(
#include <metal_stdlib>
using namespace metal;

struct Guide { float2 mv; float z, rank; };

// R86-70C Fix 3: reject pathological wheel sentinel MVs (e.g. +1088 render px) so fg_guides repairs them before MetalFX.
inline bool valid_mv(float2 mv) { return all(isfinite(mv)) && all(abs(mv) <= 512.0f); }

inline float read_z(depth2d<float, access::read> z, uint2 p) { return z.read(p); }
inline float read_z(texture2d<float, access::read> z, uint2 p) { return z.read(p).x; }

template<typename Depth>
kernel void fg_guides(Depth depth [[texture(0)]],
                      texture2d<float, access::read> motion [[texture(1)]],
                      texture2d<float, access::write> out_z [[texture(2)]],
                      texture2d<float, access::write> out_mv [[texture(3)]],
                      constant uint &reversed [[buffer(0)]],
                      uint2 group [[threadgroup_position_in_grid]],
                      uint2 tid [[thread_position_in_threadgroup]]) {
  // Full 16x16 groups including the last partial tile. A two-texel border
  // keeps repairs identical on both sides of a group boundary.
  threadgroup Guide tile[400];
  uint2 size(out_z.get_width(), out_z.get_height());
  uint2 base = group * 16;
  for (uint i = tid.y * 16 + tid.x; i < 400; i += 256) {
    uint2 p = min(max(base + uint2(i % 20, i / 20), 2u) - 2u, size - 1);
    float z = read_z(depth, p);
    float2 mv = motion.read(p).xy;
    // A negative rank cannot win. In either depth convention the
    // foreground has the highest rank. Keep the original depth separately.
    bool valid = z >= 0 && z <= 1 && valid_mv(mv);
    tile[i] = Guide{mv, z, valid ? (reversed ? z : 1 - z) : -1.0f};
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);
  uint2 p = base + tid;
  if (any(p >= size)) return;
  uint origin = tid.y * 20 + tid.x;
  Guide center = tile[origin + 42];
  float z = isfinite(center.z) ? saturate(center.z) : (reversed ? 0.0f : 1.0f);
  float2 mv = center.mv;
  if (!valid_mv(mv)) {
    mv = 0;
    float best = -1;
    for (uint y = 0; y < 5; ++y) {
      for (uint x = 0; x < 5; ++x) {
        Guide g = tile[origin + y * 20 + x];
        if (g.rank > best) {
          best = g.rank;
          mv = g.mv;
        }
      }
    }
  }
  out_z.write(float4(z), p);
  out_mv.write(float4(mv, 0, 0), p);
}

template [[host_name("fg_guides_depth")]] kernel void fg_guides<depth2d<float, access::read>>(
    depth2d<float, access::read>, texture2d<float, access::read>,
    texture2d<float, access::write>, texture2d<float, access::write>,
    constant uint &, uint2, uint2);
template [[host_name("fg_guides_float")]] kernel void fg_guides<texture2d<float, access::read>>(
    texture2d<float, access::read>, texture2d<float, access::read>,
    texture2d<float, access::write>, texture2d<float, access::write>,
    constant uint &, uint2, uint2);

// fg_guard. The per-pixel logic is src/exec/exec_fg_guard_core.h (shared verbatim with the CPU unit test
// tests/unit/test_fg_guard.cpp). Host constants must match FgGuardArgs (exec_metal.m fg_guard_args).
)"
#define XN_FG_CORE(...) #__VA_ARGS__
#include "exec_fg_guard_core.h"
#undef XN_FG_CORE
R"(
kernel void fg_guard(texture2d<float, access::read> prev [[texture(0)]],
                     texture2d<float, access::read> curr [[texture(1)]],
                     texture2d<float, access::read> generated [[texture(2)]],
                     texture2d<float, access::write> dst [[texture(3)]],
                     texture2d<float, access::read> motion [[texture(4)]],
                     constant FgGuardArgs &ga [[buffer(0)]],
                     uint2 p [[thread_position_in_grid]]) {
  dst.write(float4(fg_guard_px(prev, curr, generated, motion, ga, p), 1.0f), p);
}

// R86-56 fg_guard_comp (async present2): fg_guard + comp2d for the interpolated frame in one dispatch.
// Per-pixel logic: src/exec/exec_p2_fuse_core.h (also compiled by tests/unit/test_p2_fuse_math.cpp). The UI fetch and
// sampler below are comp2d's (exec_kernels.inc) verbatim; has0 = 1, srgb0 = 0 and the same-size read are implied
// (the host only fuses when the scene and output sizes match and sharpen != 1).
)"
#define XN_FG_CORE(...) #__VA_ARGS__
#include "exec_p2_fuse_core.h"
#undef XN_FG_CORE
R"(
kernel void fg_guard_comp(texture2d<float, access::read> prev [[texture(0)]],
                          texture2d<float, access::read> curr [[texture(1)]],
                          texture2d<float, access::read> generated [[texture(2)]],
                          texture2d<float, access::sample> t1 [[texture(3)]],
                          texture2d<float, access::read> motion [[texture(4)]],
                          texture2d<float, access::write> dst [[texture(5)]],
                          constant FgCompArgs &p [[buffer(0)]],
                          uint2 gid [[thread_position_in_grid]]) {
  if (gid.x >= p.dw || gid.y >= p.dh) return;
  constexpr sampler s(mag_filter::linear, min_filter::linear, address::clamp_to_edge);
  const float2 inv_dim = 1.0f / float2(float(p.dw), float(p.dh));
  const float2 uv = (float2(gid) + 0.5f) * inv_dim;
  float3 c = p2_store_load(fg_guard_px(prev, curr, generated, motion, p.ga, gid), p.quant);
  if (p.has1) {
    float4 ui = (t1.get_width() == p.dw && t1.get_height() == p.dh) ? t1.read(gid) : t1.sample(s, uv);
    c = p2_ui_over(c, ui, p.srgb1);
  }
  dst.write(float4(c, 1.0f), gid);
}

// R86-58: fg_guard / fg_guard_comp with prev and curr read through 18x18 threadgroup
// tiles (src/exec/exec_p2_tiled_core.h; bit-exact by construction, CPU proof tests/unit/test_p2_tiled_math.cpp). The
// host dispatches whole 16x16 groups (dispatchThreadgroups): every thread of a group loads, then out-of-image threads
// return after the barrier.
)"
#define XN_FG_CORE(...) #__VA_ARGS__
#include "exec_p2_tiled_core.h"
#undef XN_FG_CORE
R"(
kernel void fg_guard_tiled(texture2d<float, access::read> prev [[texture(0)]],
                           texture2d<float, access::read> curr [[texture(1)]],
                           texture2d<float, access::read> generated [[texture(2)]],
                           texture2d<float, access::write> dst [[texture(3)]],
                           texture2d<float, access::read> motion [[texture(4)]],
                           constant FgGuardArgs &ga [[buffer(0)]],
                           uint2 tg [[threadgroup_position_in_grid]],
                           uint2 tid [[thread_position_in_threadgroup]],
                           uint li [[thread_index_in_threadgroup]]) {
  threadgroup float sp[972], sc[972];
  const int2 org = int2(tg * 16u) - 1;
  fg_tile_load(prev, sp, org, li, 256u);
  fg_tile_load(curr, sc, org, li, 256u);
  threadgroup_barrier(mem_flags::mem_threadgroup);
  const uint2 p = tg * 16u + tid;
  if (p.x >= dst.get_width() || p.y >= dst.get_height()) return;
  const FgTile<texture2d<float, access::read>> vp = {prev, sp, org}, vc = {curr, sc, org};
  dst.write(float4(fg_guard_px(vp, vc, generated, motion, ga, p), 1.0f), p);
}

// fg_guard_comp with the tiles: the statements after the barrier are fg_guard_comp's (text-guarded by
// test_p2_fuse_math / test_p2_tiled_math), prev / curr replaced by their tile views.
kernel void fg_guard_comp_tiled(texture2d<float, access::read> prev [[texture(0)]],
                                texture2d<float, access::read> curr [[texture(1)]],
                                texture2d<float, access::read> generated [[texture(2)]],
                                texture2d<float, access::sample> t1 [[texture(3)]],
                                texture2d<float, access::read> motion [[texture(4)]],
                                texture2d<float, access::write> dst [[texture(5)]],
                                constant FgCompArgs &p [[buffer(0)]],
                                uint2 tg [[threadgroup_position_in_grid]],
                                uint2 tid [[thread_position_in_threadgroup]],
                                uint li [[thread_index_in_threadgroup]]) {
  threadgroup float sp[972], sc[972];
  const int2 org = int2(tg * 16u) - 1;
  fg_tile_load(prev, sp, org, li, 256u);
  fg_tile_load(curr, sc, org, li, 256u);
  threadgroup_barrier(mem_flags::mem_threadgroup);
  const uint2 gid = tg * 16u + tid;
  if (gid.x >= p.dw || gid.y >= p.dh) return;
  const FgTile<texture2d<float, access::read>> vp = {prev, sp, org}, vc = {curr, sc, org};
  constexpr sampler s(mag_filter::linear, min_filter::linear, address::clamp_to_edge);
  const float2 inv_dim = 1.0f / float2(float(p.dw), float(p.dh));
  const float2 uv = (float2(gid) + 0.5f) * inv_dim;
  float3 c = p2_store_load(fg_guard_px(vp, vc, generated, motion, p.ga, gid), p.quant);
  if (p.has1) {
    float4 ui = (t1.get_width() == p.dw && t1.get_height() == p.dh) ? t1.read(gid) : t1.sample(s, uv);
    c = p2_ui_over(c, ui, p.srgb1);
  }
  dst.write(float4(c, 1.0f), gid);
}
)";
