#include <metal_stdlib>
using namespace metal;

struct VsOut {
  float4 pos [[position]];
  float2 uv;
};

vertex VsOut main0(uint vid [[vertex_id]]) {
  float2 pos[3] = { float2(-1.0f, -1.0f), float2(3.0f, -1.0f), float2(-1.0f, 3.0f) };
  float2 uv[3]  = { float2(0.0f, 1.0f),   float2(2.0f, 1.0f),  float2(0.0f, -1.0f) };
  VsOut o;
  o.pos = float4(pos[vid], 0.5f, 1.0f);
  o.uv  = uv[vid];
  return o;
}
