// Steps 151, 152 and 190 written anew: the motion as a texture, the first table of the picture part, and the made picture. For ordinary pictures only (no HDR, no separate
// interface, the whole frame), which is all exec_redstone.m asks for. The two thrown pictures come as one texture (moves: both motions, nothing known = 0) and one with a bit
// for each (seen), the network's two motions as one (flow): three reads where AMD's form needs ten.
static inline half4 xn_mix4(half4 a, half4 b, float t) { return half4(mix(float4(a), float4(b), t)); }
static inline float2 xn_seen(texture2d<uint> seen, sampler near, float2 uv) {   // how far the places around are known, for each of the two
    const uint4 v = seen.gather(near, uv); const float4 a = float4(v & 1u), b = float4(v >> 1); const float2 f = fract(uv * float2(seen.get_width(), seen.get_height()) + 0.5f);
    return float2(mix(mix(a.w, a.z, f.x), mix(a.x, a.y, f.x), f.y), mix(mix(b.w, b.z, f.x), mix(b.x, b.y, f.x), f.y));
}
static inline float4 xn_moves(texture2d<float> moves, float2 uv, float wide) {
    const float2 n = float2(moves.get_width(), moves.get_height()); return moves.read(uint2(int2(uv * n - 0.5f * (n.x / wide))));
}
#if XN_STEP == 151
kernel void mlfi_4k_pass151(device uchar *s [[buffer(1)]], constant uint4 *sizes [[buffer(3)]], texture2d<half, access::write> flow [[texture(9)]], uint2 p [[thread_position_in_grid]]) {
    const uint2 size = sizes[70].xy; if (any(p >= size)) return;
    flow.write(half4(float4(*(device half4 *)(s + 6150320u + (p.x + 1u) * 8u + (p.y + 1u) * 3856u)) / float2(size).xyxy), p);
}
#elif XN_STEP == 152
kernel void mlfi_4k_pass152(device uchar *s [[buffer(1)]], constant uint4 *sizes [[buffer(3)]], texture2d<float> c0 [[texture(1)]], texture2d<float> c1 [[texture(2)]], texture2d<half> flow [[texture(3)]],
                            texture2d<float> moves [[texture(5)]], texture2d<uint> seen [[texture(6)]], sampler smooth [[sampler(0)]], uint2 p [[thread_position_in_grid]]) {
    if (any(p >= uint2(960, 540))) return;
    device half4 *to = (device half4 *)(s + (p.x + 1u) * 48u + (p.y + 1u) * 46176u); const uint2 size = sizes[72].xy;
    if (any(p >= size) || any(p >= uint2(c0.get_width(), c0.get_height()) / 4u)) { for (uint k = 0; k < 6; k++) to[k] = 0; return; }
    const float2 uv = (float2(p) + 0.5f) / float2(size); const float4 m = xn_moves(moves, uv, float(size.x)), f = float4(flow.sample(smooth, float2(half2(uv)), level(0))); const float2 known = xn_seen(seen, smooth, uv);
#define C0(at) c0.sample(smooth, clamp(at, 0.0f, 1.0f), level(0)).xyz
#define C1(at) c1.sample(smooth, clamp(at, 0.0f, 1.0f), level(0)).xyz
    const float3 was = C0(uv), now = C1(uv), b = C1(uv - m.zw), a = C0(uv - m.xy), c = C0(uv + f.xy), d = C1(uv + f.zw), y = float3(0.299f, 0.587f, 0.114f);
    const float ya = dot(y, a), yc = dot(y, c);
    to[0] = half4(float4(a, b.x)); to[1] = half4(float4(b.yz, c.xy)); to[2] = half4(float4(c.z, d)); to[3] = half4(float4(known, was.xy)); to[4] = half4(float4(was.z, now));
    to[5] = half4(float4(abs(dot(y, was) - dot(y, now)), abs(ya - dot(y, b)), abs(ya - yc), abs(yc - dot(y, d))));
}
#else
kernel void mlfi_4k_pass190(device uchar *s [[buffer(1)]], constant uint4 *sizes [[buffer(3)]], texture2d<float> c0 [[texture(1)]], texture2d<float> c1 [[texture(2)]], texture2d<half> flow [[texture(3)]],
                            texture2d<float> moves [[texture(5)]], texture2d<uint> seen [[texture(6)]], texture2d<float, access::write> made [[texture(9)]], sampler smooth [[sampler(0)]], uint2 p [[thread_position_in_grid]]) {
    const uint2 full = uint2(c0.get_width(), c0.get_height()); if (any(p >= full)) return;
    const float2 uv = (float2(p) + 0.5f) / float2(full), g = precise::max((float2(p) + 0.5f) * 0.25f - 0.5f, 0.0f); const uint2 last = sizes[90].xy - 1u, i = min(uint2(floor(g)), last), j = min(i + 1u, last); const float2 t = clamp(g - float2(i), 0.0f, 1.0f);
    // five shares of the pixel, between four places of the network's last table
#define ROW(x, y) (s + ((x) + 1u) * 12u + ((y) + 1u) * 11544u)
#define SHARES(x, y) const uint3 v##x##y = uint3(*(const device packed_uint3 *)ROW(x##_, y##_))
    const uint x0_ = i.x, x1_ = j.x, y0_ = i.y, y1_ = j.y;
#define FOUR(v) half4(as_type<half2>(v.x), as_type<half2>(v.y))
#define FIFTH(v) as_type<half2>(v.z).x
    SHARES(x0, y0); SHARES(x1, y0); SHARES(x0, y1); SHARES(x1, y1);
    const half4 w = xn_mix4(xn_mix4(FOUR(vx0y0), FOUR(vx1y0), t.x), xn_mix4(FOUR(vx0y1), FOUR(vx1y1), t.x), t.y);
    const half fifth = half(mix(float(half(mix(float(FIFTH(vx0y0)), float(FIFTH(vx1y0)), t.x))), float(half(mix(float(FIFTH(vx0y1)), float(FIFTH(vx1y1)), t.x))), t.y));
    const float4 m = xn_moves(moves, uv, float(full.x)), f = float4(flow.sample(smooth, float2(half2(uv)), level(0))); const float2 known = xn_seen(seen, smooth, uv);
#define C0(at) c0.sample(smooth, clamp(at, 0.0f, 1.0f), level(0)).xyz
#define C1(at) c1.sample(smooth, clamp(at, 0.0f, 1.0f), level(0)).xyz
    const float3 b = C1(uv - m.zw), a = C0(uv - m.xy); const float rest = float(0.5h * fifth);
    const float3 r = (a * (1.0f - known.y) + b * known.y) * float(w.x) + (b * (1.0f - known.x) + a * known.x) * float(w.y) + C0(uv + f.xy) * float(w.z) + C1(uv + f.zw) * float(w.w) + c0.read(p).xyz * rest + c1.read(p).xyz * rest;
    made.write(float4(r, 1.0f), p);
}
#endif
