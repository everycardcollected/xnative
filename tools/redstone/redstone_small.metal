// redstone_small.metal: redstone_made (redstone_move.metal) for a network that works at a smaller size than the picture: the shares lie at a quarter of the NETWORK's size (frame[0].zw), everything
// else is read by relative place already. Same size: the same picture. Made into data/redstone/live/redstone_small.metallib (make.sh).
#include <metal_stdlib>
using namespace metal;
constant float EMPTY = 65504.0f;   // the largest half: no motion known here

// The made picture, as AMD's last step mixes it: the last and the new picture along the thrown motion (a, b), the same along the network's own motion (c, d), and both as they
// are. For ordinary pictures only (no HDR, no separate interface, the whole frame), which is all exec_redstone.m asks for. The repair: where nothing was thrown, AMD takes a
// and b from the same place, unmoved, which leaves strips of the wrong thing under a car. Here the other one counts instead, and where neither is known, c and d.
static inline float4 known(texture2d<uint> t, sampler s, float2 uv) { return float4(t.gather(s, uv, int2(0), component::y) >= 1u && t.gather(s, uv, int2(0), component::x) != as_type<uint>(half2(EMPTY))); }
static inline float between(float4 k, float2 f) { return mix(mix(k.w, k.z, f.x), mix(k.x, k.y, f.x), f.y); }
kernel void redstone_made_small(texture2d<float> c0 [[texture(1)]], texture2d<float> c1 [[texture(2)]], texture2d<float> flow0 [[texture(3)]], texture2d<float> flow1 [[texture(4)]],
                          texture2d<uint> thrown0 [[texture(5)]], texture2d<uint> thrown1 [[texture(6)]], texture2d<float> shares [[texture(8)]], texture2d<float, access::write> made [[texture(9)]],
                          sampler smooth [[sampler(0)]], constant uint4 *frame [[buffer(2)]], constant uint4 *sizes [[buffer(3)]], uint2 p [[thread_position_in_grid]]) {
  const uint2 full = uint2(c0.get_width(), c0.get_height()); if (any(p >= full)) return;
  const float2 uv = (float2(p) + 0.5f) / float2(full), n = float2(thrown0.get_width(), thrown0.get_height()), f = fract(uv * n + 0.5f);
  const float4 w = shares.sample(smooth, (float2(p) + 0.5f) * (float2(frame[0].zw) / float2(full)) * 0.25f / float2(sizes[90].xy), level(0)); const float rest = 0.5f * (1 - dot(w, 1));
  const uint2 at = uint2(int2(uv * n - 0.5f * (n.x / float(full.x)))), t0 = thrown0.read(at).xy, t1 = thrown1.read(at).xy, none = uint2(as_type<uint>(half2(EMPTY)), 0);
  const bool has0 = t0.y >= 1 && t0.x != none.x, has1 = t1.y >= 1 && t1.x != none.x;
  const float2 v0 = has0 ? float2(as_type<half2>(t0.x)) : 0, v1 = has1 ? float2(as_type<half2>(t1.x)) : 0;
  const float2 at0 = uv + flow0.sample(smooth, float2(half2(uv)), level(0)).xy, at1 = uv + flow1.sample(smooth, float2(half2(uv)), level(0)).xy;
#define SEE(t, at) t.sample(smooth, saturate(at), level(0)).xyz
  const float3 c = SEE(c0, at0), d = SEE(c1, at1), was = c0.read(p).xyz, is = c1.read(p).xyz;
  float3 a = SEE(c0, uv - v0), b = SEE(c1, uv - v1);
  if (!has0 && !has1) { const float z = w.z + w.w; if (all(at0 == saturate(at0)) && all(at1 == saturate(at1))) a = b = mix(c, d, z > 1e-3f ? w.w / z : 0.5f); }
  else if (!has0) a = b;
  else if (!has1) b = a;
  const float k0 = between(known(thrown0, smooth, uv), f), k1 = between(known(thrown1, smooth, uv), f);
  made.write(float4(mix(a, b, k1) * w.x + mix(b, a, k0) * w.y + c * w.z + d * w.w + (was + is) * rest, 1), p);
}

// A smaller copy for the network: four samples a pixel, which is the exact mean of 2x2 at half the size.
kernel void redstone_less(texture2d<float> from [[texture(0)]], texture2d<float, access::write> to [[texture(1)]], sampler smooth [[sampler(0)]], uint2 p [[thread_position_in_grid]]) {
  const float2 n = float2(to.get_width(), to.get_height()); if (any(float2(p) >= n)) return;
#define HERE(x, y) from.sample(smooth, (float2(p) + float2(x, y)) / n, level(0))
  to.write(0.25f * (HERE(.25f, .25f) + HERE(.75f, .25f) + HERE(.25f, .75f) + HERE(.75f, .75f)), p);
}
