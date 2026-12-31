// Samples rows of the bindless view table for test_exec_places_gpu.m
#include <metal_stdlib>
using namespace metal;

struct Env {
  ulong user, window, views;
};

struct View2D {
  texture2d<float> read;
  ulong write;
  uint word1, word3, levels, generation;
};

struct ViewArr {
  texture2d_array<float> read;
  ulong write;
  uint word1, word3, levels, generation;
};

struct Query {
  uint row;
  uint mip;
  uint slice;
  uint is_array;
  float u;
  float v;
  uint pad0;
  uint pad1;
};

struct Args {
  ulong queries_va;
  ulong out_va;
  uint  count;
  uint  pad;
};

kernel void sample_bc(constant Env &env [[buffer(0)]], uint gid [[thread_position_in_grid]]) {
  const device Args &args = *(const device Args *)env.user;
  if (gid >= args.count) return;
  const device ulong *window = (const device ulong *)env.window;
  const device Query *queries = (const device Query *)(args.queries_va + window[args.queries_va >> 30]);
  device float4 *out = (device float4 *)(args.out_va + window[args.out_va >> 30]);
  Query q = queries[gid];
  constexpr sampler nearest(coord::normalized, address::clamp_to_edge, filter::nearest, mip_filter::nearest);
  if (q.is_array != 0u) {
    const device ViewArr &v = ((const device ViewArr *)env.views)[q.row];
    out[gid] = v.read.sample(nearest, float2(q.u, q.v), q.slice, level(float(q.mip)));
  } else {
    const device View2D &v = ((const device View2D *)env.views)[q.row];
    out[gid] = v.read.sample(nearest, float2(q.u, q.v), level(float(q.mip)));
  }
}
