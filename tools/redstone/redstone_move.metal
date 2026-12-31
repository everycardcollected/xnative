// redstone_move.metal: the steps around AMD's network (exec_redstone.m): before it what its own helper shaders do, written for this chip; after it the made picture, with two repairs AMD's last step does not have.
#include <metal_stdlib>
using namespace metal;
struct Move { uint2 in, out, small; uint reversed, pad; float2 mv_scale; float amount, sign; };
struct Forward { float4x4 to_cur, to_prev2; uint2 out, small; uint cam, pad[3]; };
constant float EMPTY = 65504.0f;   // the largest half: no motion known here

// The motion of the nearest of nine neighbours, as a part of the picture (previous minus current), and the depth of the pixel itself.
kernel void redstone_dilate(constant Move &m [[buffer(0)]], texture2d<float> motion [[texture(0)]], texture2d<float> depth [[texture(1)]],
                            texture2d<float, access::write> mv [[texture(2)]], texture2d<float, access::write> z [[texture(3)]], uint2 p [[thread_position_in_grid]]) {
  if (any(p >= m.small)) return;
  const int2 in = int2(m.in), half_in = in / 2, small = int2(m.small);
  const int2 mid = (int2(p) * in + half_in) / small;
  const float own = depth.read(uint2(mid)).x;
  float best = own; int2 from = mid;
  for (int x = -1; x <= 1; x++) for (int y = -1; y <= 1; y++) {
    if (!x && !y) continue;
    const int2 q = clamp(((int2(p) + int2(x, y)) * in + half_in) / small, int2(0), in - 1);
    const float d = depth.read(uint2(q)).x;
    if (m.reversed ? d > best : d < best) { best = d; from = q; }
  }
  z.write(float4(own), p);
  mv.write(float4(motion.read(uint2(from)).xy * m.mv_scale, 0, 0), p);
}

kernel void redstone_splat(constant Move &m [[buffer(0)]], device atomic_ulong *to [[buffer(1)]], texture2d<float> flow [[texture(0)]], texture2d<float> depth [[texture(1)]],
                           uint2 p [[thread_position_in_grid]]) {
  if (any(p >= m.small)) return;
  const float2 v = flow.read(p).xy; const bool known = v.x != EMPTY;
  const float2 by = known ? v * (m.amount * m.sign) : float2(0);
  float d = max(depth.read(p).x, 1e-37f);
  if (!m.reversed) d = 1.0f - d;
  const uint near = max(as_type<uint>(d), 1u);
  const uint2 half_v = known ? uint2(as_type<ushort2>(half2(by))) : uint2(as_type<ushort>(half(EMPTY)));
  const ulong value = (ulong(near) << 32) | (half_v.y << 16) | half_v.x;
  const int2 at = int2(float2(0.5f) + float2(p) + by * float2(m.small)), size = int2(m.small);
  for (int y = 0; y < 2; y++) for (int x = 0; x < 2; x++) {
    const int2 q = at + int2(x, y);
    if (all(q >= 0) && all(q < size)) atomic_max_explicit(to + q.y * size.x + q.x, value, memory_order_relaxed);
  }
}

// For the last picture: where its pixels are now (as "previous minus current" again). Where they went with the camera then, they do now; else what was thrown there.
kernel void redstone_forward(constant Forward &f [[buffer(0)]], device const uint2 *thrown [[buffer(1)]], texture2d<float> mv0 [[texture(0)]], texture2d<float> depth0 [[texture(1)]],
                             texture2d<float, access::write> out [[texture(2)]], uint2 p [[thread_position_in_grid]]) {
  if (any(p >= f.small)) return;
  const float2 uv = float2(p) / float2(f.small);
  const float4 clip = float4(uv.x * 2 - 1, 1 - uv.y * 2, max(depth0.read(p).x, 1e-37f), 1);
  const float4 a = f.to_prev2 * clip; const float2 was = float2(a.x / a.w, -a.y / a.w) * 0.5f + 0.5f;
  const float2 off = (uv + mv0.read(p).xy - was) * float2(f.out);
  float2 r;
  if (max(abs(off.x), abs(off.y)) <= 2.0f) {
    const float4 b = f.to_cur * clip; r = -(float2(b.x / b.w, -b.y / b.w) * 0.5f + 0.5f - uv);
  } else {
    const uint2 t = thrown[p.y * f.small.x + p.x]; const float2 v = float2(as_type<half2>(t.x));
    r = t.y > 0 && v.x != EMPTY ? v : float2(EMPTY);
  }
  out.write(float4(r, 0, 0), p);
}

kernel void redstone_unpack(constant Move &m [[buffer(0)]], device const uint2 *from [[buffer(1)]], texture2d<uint, access::write> to [[texture(0)]], uint2 p [[thread_position_in_grid]]) {
  if (all(p < m.small)) to.write(uint4(from[p.y * m.small.x + p.x], 0, 0), p);
}

// Both thrown pictures for the short forms of the steps 152 and 190 (picture.h): the two motions side by side (0 where none is known), and a bit for each that is known.
kernel void redstone_pair(constant Move &m [[buffer(0)]], device const uint2 *from0 [[buffer(1)]], device const uint2 *from1 [[buffer(2)]], texture2d<half, access::write> moves [[texture(0)]],
                          texture2d<uint, access::write> seen [[texture(1)]], uint2 p [[thread_position_in_grid]]) {
  if (any(p >= m.small)) return;
  const uint at = p.y * m.small.x + p.x, none = as_type<uint>(half2(EMPTY)); const uint2 a = from0[at], b = from1[at]; const half2 va = as_type<half2>(a.x), vb = as_type<half2>(b.x);
  moves.write(half4(va.x == half(EMPTY) ? half2(0) : va, vb.x == half(EMPTY) ? half2(0) : vb), p);
  seen.write(uint4(uint(a.y >= 1 && a.x != none) | uint(b.y >= 1 && b.x != none) << 1, 0, 0, 0), p);
}

// The last table of the network holds five shares for every fourth pixel: how much each of the pictures below counts there (the fifth is the rest to 1). Where the network can
// not decide between two of them, as at the edge of a shadow that moves over a road, it takes one and the other in turn from place to place, and the edge becomes a comb with
// teeth of 4 pixels. Such a pattern, and only that (it must go up and down over three places, an ordinary edge does not), is taken out here: both count half then.
static inline float2 comb(float4 a, float4 b, float4 c, float4 d, float4 e) {   // five places in a row, the difference of two shares: how much of it is comb (0 to 1), for both pairs
  const float2 v[5] = {a.zx - a.wy, b.zx - b.wy, c.zx - c.wy, d.zx - d.wy, e.zx - e.wy};
  const float2 l = v[0] - 2 * v[1] + v[2], m = v[1] - 2 * v[2] + v[3], r = v[2] - 2 * v[3] + v[4], size = abs(m) * 0.25f;
  return select(float2(0), min(min(abs(l), abs(r)) / max(abs(m), 1e-6f), 1.0f) * saturate(size / 0.06f - 0.3f), l * m < 0 && r * m < 0);
}
kernel void redstone_even(device const uchar *s [[buffer(1)]], constant uint4 *sizes [[buffer(3)]], texture2d<float, access::write> shares [[texture(8)]], uint2 p [[thread_position_in_grid]]) {
  const int2 last = int2(sizes[90].xy) - 1, q = int2(p); if (any(q > last)) return;
#define AT(right, down) ({ const int2 o = clamp(q + int2(right, down), int2(0), last); const packed_uint2 v = *(device const packed_uint2 *)(s + uint(o.x + 1) * 12u + uint(o.y + 1) * 11544u); float4(half4(as_type<half2>(v[0]), as_type<half2>(v[1]))); })
  const float4 w = AT(0, 0), l = AT(-1, 0), r = AT(1, 0), u = AT(0, -1), d = AT(0, 1);
  const float2 a = comb(AT(-2, 0), l, w, r, AT(2, 0)), b = comb(AT(0, -2), u, w, d, AT(0, 2)); const float x = max(a.x, a.y), y = max(b.x, b.y);
  shares.write(x >= y ? w + x * 0.25f * (l - 2 * w + r) : w + y * 0.25f * (u - 2 * w + d), p);
}

// The made picture, as AMD's last step mixes it: the last and the new picture along the thrown motion (a, b), the same along the network's own motion (c, d), and both as they
// are. For ordinary pictures only (no HDR, no separate interface, the whole frame), which is all exec_redstone.m asks for. The repair: where nothing was thrown, AMD takes a
// and b from the same place, unmoved, which leaves strips of the wrong thing under a car. Here the other one counts instead, and where neither is known, c and d.
static inline float4 known(texture2d<uint> t, sampler s, float2 uv) { return float4(t.gather(s, uv, int2(0), component::y) >= 1u && t.gather(s, uv, int2(0), component::x) != as_type<uint>(half2(EMPTY))); }
static inline float between(float4 k, float2 f) { return mix(mix(k.w, k.z, f.x), mix(k.x, k.y, f.x), f.y); }
kernel void redstone_made(texture2d<float> c0 [[texture(1)]], texture2d<float> c1 [[texture(2)]], texture2d<float> flow0 [[texture(3)]], texture2d<float> flow1 [[texture(4)]],
                          texture2d<uint> thrown0 [[texture(5)]], texture2d<uint> thrown1 [[texture(6)]], texture2d<float> shares [[texture(8)]], texture2d<float, access::write> made [[texture(9)]],
                          sampler smooth [[sampler(0)]], constant uint4 *sizes [[buffer(3)]], uint2 p [[thread_position_in_grid]]) {
  const uint2 full = uint2(c0.get_width(), c0.get_height()); if (any(p >= full)) return;
  const float2 uv = (float2(p) + 0.5f) / float2(full), n = float2(thrown0.get_width(), thrown0.get_height()), f = fract(uv * n + 0.5f);
  const float4 w = shares.sample(smooth, (float2(p) + 0.5f) * 0.25f / float2(sizes[90].xy), level(0)); const float rest = 0.5f * (1 - dot(w, 1));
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
