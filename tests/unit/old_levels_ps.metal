#include <metal_stdlib>
using namespace metal;
fragment float4 old_levels_ps(float4 at [[position]]) { return float4(uint3(uint2(at.xy) & 255u, 0x5au).xyzz * uint4(1, 1, 1, 2)) / 255.0f; }
