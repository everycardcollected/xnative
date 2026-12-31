namespace xn {
using F8 = spvUnsafeArray<float, 8>;
using H8 = spvUnsafeArray<half, 8>;
// Lane l holds column l%16, rows 8*(l/16) and the next seven: AMD's own order. The left matrices (weights) are the same.
// AMD's 8-bit number: sign, 4 bits exponent (bias 7), 3 bits mantissa; largest 448
static inline half f8_dec(uint b) { half v = as_type<half>(ushort((b & 0x7fu) << 7)) * 256.0h; return (b & 0x80u) ? -v : v; }
static inline half f8_round(float x) {
    float a = min(fabs(x), 448.0f);
    int e = max(int((as_type<uint>(a) >> 23) & 255u) - 127, -6);
    float r = min(ldexp(rint(ldexp(a, 3 - e)), e - 3), 448.0f);
    return half(x < 0.0f ? -r : r);
}
static inline uint f8_enc(half v) { uint s = as_type<ushort>(v) >> 15; return (s << 7) | ((as_type<ushort>(half(fabs(v) * 0.00390625h)) >> 7) & 0x7fu); }
#define XN_AT(i) uint row = 8u * (lane >> 4) + uint(i), col = lane & 15u; uint major = lay == 0u ? row : col, minor = lay == 0u ? col : row
template <typename P> static inline F8 load_float(uint lane, P p, uint lay, uint st) { F8 r; for (int i = 0; i < 8; i++) { XN_AT(i); r[i] = as_type<float>(p[major * st + minor]); } return r; }
template <typename P> static inline H8 load_half(uint lane, P p, uint lay, uint st) { H8 r; for (int i = 0; i < 8; i++) { XN_AT(i); r[i] = as_type<half2>(p[major * st + (minor >> 1)])[minor & 1u]; } return r; }
template <typename P> static inline H8 load_f8(uint lane, P p, uint lay, uint st) { H8 r; for (int i = 0; i < 8; i++) { XN_AT(i); r[i] = f8_dec((p[major * st + (minor >> 2)] >> (8u * (minor & 3u))) & 255u); } return r; }
template <typename P> static inline H8 load_left_half(uint lane, P p, uint lay, uint st) { return load_half(lane, p, lay, st); }
template <typename P> static inline H8 load_left_f8(uint lane, P p, uint lay, uint st) { return load_f8(lane, p, lay, st); }
static inline void store_float(uint lane, threadgroup uint* p, F8 v, uint lay, uint st) { for (int i = 0; i < 8; i++) { XN_AT(i); p[major * st + minor] = as_type<uint>(v[i]); } }
static inline void store_half(uint lane, device uint* p, H8 v, uint lay, uint st) { for (int i = 0; i < 8; i++) { XN_AT(i); ((device half*)(p + major * st))[minor] = v[i]; } }
static inline void store_f8(uint lane, device uint* p, H8 v, uint lay, uint st) { for (int i = 0; i < 8; i++) { XN_AT(i); ((device uchar*)(p + major * st))[minor] = uchar(f8_enc(v[i])); } }
static inline F8 mul(uint lane, H8 a, H8 b, F8 c) {
    half4 a0(a[0], a[1], a[2], a[3]), a1(a[4], a[5], a[6], a[7]), b0(b[0], b[1], b[2], b[3]), b1(b[4], b[5], b[6], b[7]);
    ushort o = ushort(lane) ^ 16; bool lo = lane < 16;
    half4 q0 = simd_shuffle(b0, o), q1 = simd_shuffle(b1, o);
    half4 B[4] = { lo ? b0 : q0, lo ? b1 : q1, lo ? q0 : b0, lo ? q1 : b1 };
    float4 c0(c[0], c[1], c[2], c[3]), c1(c[4], c[5], c[6], c[7]);
    for (ushort k = 0; k < 16; k++) {
        ushort s = k + (ushort(lane) & 16); float x = float(B[k >> 2][k & 3]);
        c0 = fma(float4(simd_shuffle(a0, s)), float4(x), c0); c1 = fma(float4(simd_shuffle(a1, s)), float4(x), c1);
    }
    F8 r; for (int i = 0; i < 4; i++) { r[i] = c0[i]; r[i + 4] = c1[i]; } return r;
}
static inline H8 float_to_half(F8 a) { H8 r; for (int i = 0; i < 8; i++) r[i] = half(a[i]); return r; }
static inline H8 float_to_f8(F8 a) { H8 r; for (int i = 0; i < 8; i++) r[i] = f8_round(a[i]); return r; }
static inline F8 half_to_float(H8 a) { F8 r; for (int i = 0; i < 8; i++) r[i] = float(a[i]); return r; }
static inline F8 f8_to_float(H8 a) { return half_to_float(a); }
#undef XN_AT
}
