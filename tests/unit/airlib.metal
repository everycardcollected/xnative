// airlib.metal: two functions for test_airlib.c, compiled into one library and each into its own
#include <metal_stdlib>
using namespace metal;
struct V { float4 at [[position]]; float2 uv [[user(a0)]]; float clip [[clip_distance]] [1]; };
struct P { uint id [[primitive_id]]; };
#if PART != 2
[[mesh]] void main0(mesh<V, P, 4, 2, topology::triangle> m, uint i [[thread_index_in_threadgroup]]) {
  if (!i) m.set_primitive_count(2);
  V v; v.at = float4(i & 1, i >> 1, 0.5f, 1.0f); v.uv = v.at.xy * 0.5f; v.clip[0] = float(i); m.set_vertex(i, v);
  if (i < 2) { P p; p.id = i; m.set_primitive(i, p); m.set_index(i * 3, i); m.set_index(i * 3 + 1, i + 1); m.set_index(i * 3 + 2, 3); }
}
#endif
#if PART != 1
kernel void other(device float *o [[buffer(0)]], uint i [[thread_position_in_grid]]) { o[i] = sin(o[i]) + 1.0f; }
#endif
