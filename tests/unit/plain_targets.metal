// Each stage goes in its own library. The scissor picks the part of the triangle to paint.
#include <metal_stdlib>
using namespace metal;
struct Env { ulong user, window, views; };

#if KIND == 0
vertex float4 triangle(uint i [[vertex_id]]) {
  return float4(i == 1 ? 3.0f : -1.0f, i == 2 ? 3.0f : -1.0f, 0.5f, 1.0f);
}
#elif KIND == 1
struct Scene {
  float2 rg [[color(0)]];
  float4 a [[color(1)]];
  float4 b [[color(2)]];
  float light [[color(3)]];
  float z [[depth(any)]];
};
fragment Scene paint(constant Env &env [[buffer(0)]]) {
  const float n = float(*(const device uint *)env.user);
  const float v = n / 3.0f;   // 85, 170, 255 in the colour targets
  return Scene{float2(v, 1 - v), float4(1, v, 0, 1), float4(0, 1, v, 1), n / 4.0f, 1 - n / 4.0f};
}
#else
// Read the row itself, so a fresh binding of the view cannot hide a missed row change.
struct Row { texture2d<float> image; ulong write; uint word1, word3, levels, generation; };
fragment float4 show(constant Env &env [[buffer(0)]], float4 at [[position]]) {
  const uint row = *(const device uint *)env.user;
  return ((const device Row *)env.views)[row].image.read(uint2(at.xy));
}
#endif
