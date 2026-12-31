// One ray for each query through the scene table, looked up as the translated ray shaders do (g_rt_lookup, rt.c).
#include <metal_stdlib>
#include <metal_raytracing>
using namespace metal;
struct Tlas { ulong guest_va, res, meta; uint count, flags; ulong generation, pad; };
struct Table { uint count, enabled; ulong blas_hash, pad0, pad1; Tlas tlas[64]; };
struct Args { ulong scene_va, out_va; };
// out: distance of the hit; -1: the ray missed; -2: no such scene, or it is switched off
kernel void look(constant ulong *env [[buffer(0)]], uint i [[thread_position_in_grid]]) {
  const device Args &a = *(const device Args *)env[0];
  const device ulong *window = (const device ulong *)env[1];
  const device Table *t = (const device Table *)env[7];
  device float *out = (device float *)(a.out_va + window[a.out_va >> 30]);
  float d = -2.0f;
  for (uint k = 0; t && k < min(t->count, 64u); k++) {
    if (t->tlas[k].guest_va != a.scene_va || !(t->tlas[k].flags & 2u) || !t->tlas[k].res || !t->tlas[k].meta) continue;
    raytracing::instance_acceleration_structure s = *(const device raytracing::instance_acceleration_structure *)&t->tlas[k].res;
    raytracing::intersector<raytracing::triangle_data, raytracing::instancing> q;
    q.assume_geometry_type(raytracing::geometry_type::triangle);
    q.force_opacity(raytracing::forced_opacity::opaque);
    auto h = q.intersect(raytracing::ray(float3(float(i) * 10.0f + 0.25f, 0.25f, 0.0f), float3(0, 0, 1), 0.0f, 100.0f), s, 0xffu);
    d = h.type == raytracing::intersection_type::triangle ? h.distance : -1.0f;
    break;
  }
  out[i] = d;
}
