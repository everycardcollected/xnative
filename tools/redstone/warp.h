// Step 54 written anew: the motion at twice the size, both pictures' features fetched along it, four pixels averaged to one. AMD's converted form keeps all four pixels
// at once; here one after the other, a row of numbers at a time.
static inline half4 xn_mix(half4 a, half4 b, float t) { return half4(mix(float4(a), float4(b), t)); }
static inline half3 xn_mix(half3 a, half3 b, float t) { return half3(mix(float3(a), float3(b), t)); }
kernel void mlfi_4k_pass54(device uchar *s [[buffer(1)]], constant uint4 *sizes [[buffer(3)]], uint3 g [[thread_position_in_grid]]) {
    const uint2 p = g.xy; if (any(p >= uint2(240, 144))) return;
    device half4 *to = (device half4 *)(s + 6082576u + (p.x + 1u) * 64u + (p.y + 1u) * 16512u);
    const bool in = all(p < sizes[24].xy); const uint2 last = sizes[23].xy - 1u; const float2 full = float2(sizes[1].xy) - 1.0f; const int2 most = int2(sizes[1].xy - 1u);
    half3 a0 = 0, a1 = 0, a2 = 0, b0 = 0, b1 = 0, b2 = 0; half4 l0 = 0, l1 = 0, move = 0; half l2 = 0;
    for (uint i = 0; i < 4; i++) {
        const uint2 q = 2u * p + uint2(i & 1u, i >> 1); device half4 *out = (device half4 *)(s + 8493328u + (q.x + 1u) * 8u + (q.y + 1u) * 3856u);
        if (!in) { *out = 0; continue; }
        const float2 f = precise::max((float2(q) + 0.5f) * 0.25f - 0.5f, 0.0f); const uint2 c = min(uint2(floor(f)), last), d = min(c + 1u, last); const float2 t = clamp(f - float2(c), 0.0f, 1.0f);
        const device half4 *t00 = (const device half4 *)(s + 5774736u + (c.x + 1u) * 32u + (c.y + 1u) * 4160u), *t10 = (const device half4 *)(s + 5774736u + (d.x + 1u) * 32u + (c.y + 1u) * 4160u);
        const device half4 *t01 = (const device half4 *)(s + 5774736u + (c.x + 1u) * 32u + (d.y + 1u) * 4160u), *t11 = (const device half4 *)(s + 5774736u + (d.x + 1u) * 32u + (d.y + 1u) * 4160u);
#define AT(k) xn_mix(xn_mix(t00[k], t10[k], t.x), xn_mix(t01[k], t11[k], t.x), t.y)
        const half4 v = 4.0h * AT(0); l0 += AT(1); l1 += AT(2); l2 += AT(3).x; move += v; *out = v;
#undef AT
        for (uint k = 0; k < 2; k++) {   // the last picture along the first pair of numbers, the new one along the second
            const float2 w = (((float2(q) + float2(k ? v.zw : v.xy)) * 2.0f) / full) * 0.5f * full, e = floor(w), r = w - e; const int2 n = int2(e), x = clamp(int2(n.x, n.x + 1), 0, most.x) + 1, y = clamp(int2(n.y, n.y + 1), 0, most.y) + 1;
            const uint c0 = k ? 6u : 0u, c1 = k ? 24u : 12u;   // bytes: three colours, then six features
#define P(x, y, b) half3(*(const device packed_half3 *)(s + uint(x) * 36u + uint(y) * 17352u + (b)))
#define AT(b) xn_mix(xn_mix(P(x.x, y.x, b), P(x.y, y.x, b), r.x), xn_mix(P(x.x, y.y, b), P(x.y, y.y, b), r.x), r.y)
            const half3 u0 = AT(c0), u1 = AT(c1), u2 = AT(c1 + 6u); if (k) { b0 += u0; b1 += u1; b2 += u2; } else { a0 += u0; a1 += u1; a2 += u2; }
        }
    }
    if (!in) { for (uint k = 0; k < 8; k++) to[k] = 0; return; }
    const half z = 0.25h;
    to[0] = z * half4(a0, b0.x); to[1] = z * half4(b0.yz, a1.xy); to[2] = z * half4(a1.z, a2); to[3] = z * half4(b1, b2.x);
    to[4] = half4(z * b2.yz, 0.5h, z * l0.x); to[5] = z * half4(l0.yzw, l1.x); to[6] = z * half4(l1.yzw, l2); to[7] = 0.125h * move;
}
