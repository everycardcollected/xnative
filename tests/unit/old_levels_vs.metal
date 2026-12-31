#include <metal_stdlib>
using namespace metal;
vertex float4 old_levels_vs(uint i [[vertex_id]]) { return float4(i & 1 ? 3.0f : -1.0f, i & 2 ? -3.0f : 1.0f, 0.0f, 1.0f); }
