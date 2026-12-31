#include <MetalPerformancePrimitives/MetalPerformancePrimitives.h>
namespace xn {
using F8 = spvUnsafeArray<float, 8>;
using H8 = spvUnsafeArray<half, 8>;
// AMD's 8-bit number: sign, 4 bits exponent (bias 7), 3 bits mantissa; largest 448
static inline half f8_dec(uint b) { half v = as_type<half>(ushort((b & 0x7fu) << 7)) * 256.0h; return (b & 0x80u) ? -v : v; }
static inline half f8_round(float x) {
    float a = min(fabs(x), 448.0f);
    int e = max(int((as_type<uint>(a) >> 23) & 255u) - 127, -6);
    float r = min(ldexp(rint(ldexp(a, 3 - e)), e - 3), 448.0f);
    return half(x < 0.0f ? -r : r);
}
static inline uint f8_enc(half v) { uint s = as_type<ushort>(v) >> 15; return (s << 7) | ((as_type<ushort>(half(fabs(v) * 0.00390625h)) >> 7) & 0x7fu); }
// Everything stands turned over: a row is AMD's column (a pixel), a column AMD's row (a channel), so that the four numbers next to each other in memory lie in one lane.
// This is the matrix hardware's own order for 16x16: lane l holds rows (l%8)/2 + 4*(l/16) and 8 further, columns 4*(l%2) + 8*(l/8%2) and the next three (layout.metal asks for it). C += A*B becomes C' += B' * A turned over.
static inline uint four_of(uint lane) { return (lane & 1u) + 2u * ((lane >> 3) & 1u); }   // which four columns
static inline uint row_of(uint lane, int i) { return ((lane & 7u) >> 1) + 4u * (lane >> 4) + 8u * uint(i >> 2); }
static inline uint col_of(uint lane, int i) { return 4u * four_of(lane) + uint(i & 3); }
static inline H8 pack(half4 a, half4 b) { H8 r; for (int i = 0; i < 4; i++) { r[i] = a[i]; r[i + 4] = b[i]; } return r; }
template <typename P> static inline half4 four_half(P p, uint at) { return half4(as_type<half2>(p[at]), as_type<half2>(p[at + 1])); }
template <typename P> static inline half4 four_f8(P p, uint at) { const uint x = p[at]; return half4(f8_dec(x & 255u), f8_dec((x >> 8) & 255u), f8_dec((x >> 16) & 255u), f8_dec(x >> 24)); }
// st: 4-byte words from one row of ours to the next
template <typename P> static inline H8 rows_half(uint lane, P p, uint st) { const uint a = row_of(lane, 0) * st + 2u * four_of(lane); return pack(four_half(p, a), four_half(p, a + 8u * st)); }
template <typename P> static inline H8 rows_f8(uint lane, P p, uint st) { const uint a = row_of(lane, 0) * st + four_of(lane); return pack(four_f8(p, a), four_f8(p, a + 8u * st)); }
template <typename P> static inline H8 load_half(uint lane, P p, uint, uint st) { return rows_half(lane, p, st); }
template <typename P> static inline H8 load_f8(uint lane, P p, uint, uint st) { return rows_f8(lane, p, st); }
template <typename P> static inline F8 load_float(uint lane, P p, uint, uint st) { F8 r; for (int i = 0; i < 8; i++) r[i] = as_type<float>(p[row_of(lane, i) * st + col_of(lane, i)]); return r; }
// kept for a moment between two steps of the same group: any order does, as long as both sides use it (lay 0)
static inline F8 load_float(uint lane, threadgroup uint* p, uint, uint) { F8 r; for (int i = 0; i < 8; i++) r[i] = as_type<float>(p[lane * 8u + uint(i)]); return r; }
static inline void store_float(uint lane, threadgroup uint* p, F8 v, uint lay, uint st) {   // lay 1: for ordinary code that reads the numbers one by one, a row of ours after the other
    for (int i = 0; i < 8; i++) p[lay ? row_of(lane, i) * st + col_of(lane, i) : lane * 8u + uint(i)] = as_type<uint>(v[i]);
}
static inline void store_half(uint lane, device uint* p, H8 v, uint, uint st) {
    const uint a = row_of(lane, 0) * st + 2u * four_of(lane);
    st *= 8u; p[a] = as_type<uint>(half2(v[0], v[1])); p[a + 1] = as_type<uint>(half2(v[2], v[3])); p[a + st] = as_type<uint>(half2(v[4], v[5])); p[a + st + 1] = as_type<uint>(half2(v[6], v[7]));
}
static inline void store_f8(uint lane, device uint* p, H8 v, uint, uint st) {
    const uint a = row_of(lane, 0) * st + four_of(lane);
    st *= 8u; p[a] = f8_enc(v[0]) | f8_enc(v[1]) << 8 | f8_enc(v[2]) << 16 | f8_enc(v[3]) << 24; p[a + st] = f8_enc(v[4]) | f8_enc(v[5]) << 8 | f8_enc(v[6]) << 16 | f8_enc(v[7]) << 24;
}
struct Place { device uint* at; };
// The weights stay in memory (the hardware takes 16x16 only when one side is read from there): a row there is one channel to make, a column one channel to read.
template <typename W, int ROW> static inline F8 mul(uint, device uint* a, H8 b, F8 c) {
    using namespace mpp::tensor_ops;
    constexpr auto what = matmul2d_descriptor(16, 16, 16, false, true, false, matmul2d_descriptor::mode::multiply_accumulate);
    typedef tensor<device W, dextents<int, 2>, tensor_inline> Weights;
    matmul2d<what, execution_simdgroup> op;
    Weights right((typename Weights::data_handle_type)a, dextents<int, 2>(16, 16), array<int, 2>{1, ROW});
    auto left = op.template get_left_input_cooperative_tensor<half, W, float>();
    auto to = op.template get_destination_cooperative_tensor<remove_addrspace_t<decltype(left)>, Weights, float>();
    for (ushort i = 0; i < 8; i++) { left[i] = b[i]; to[i] = c[i]; }
    op.run(left, right, to);
    F8 r; for (ushort i = 0; i < 8; i++) r[i] = to[i]; return r;
}
static inline F8 mul_half(uint lane, device uint* a, H8 b, F8 c) { return mul<half, 16>(lane, a, b, c); }
static inline F8 mul_f8(uint lane, device uint* a, H8 b, F8 c) { return mul<metal_fp8_e4m3_format, 16>(lane, a, b, c); }
static inline F8 mul_f8_64(uint lane, device uint* a, H8 b, F8 c) { return mul<metal_fp8_e4m3_format, 64>(lane, a, b, c); }   // rows 64 numbers apart
// AMD's rule at the right, lower and last edge of a table: numbers outside of it are zero.
template <typename M> static inline void edge(uint lane, thread M& m, uint3 base, uint2 sizes, uint depth, uint step) {
    const bool half_depth = depth % 16u == 8u && base.z + 16u > depth;
    for (int i = 0; i < 8; i++) if (any(base.xy + uint2(step * row_of(lane, i), 0u) >= sizes) || (half_depth && col_of(lane, i) >= 8u)) m.m_matrix[i] = 0;
}
static inline H8 float_to_half(F8 a) { H8 r; for (int i = 0; i < 8; i++) r[i] = half(a[i]); return r; }
static inline H8 float_to_f8(F8 a) { H8 r; for (int i = 0; i < 8; i++) r[i] = f8_round(a[i]); return r; }
static inline F8 half_to_float(H8 a) { F8 r; for (int i = 0; i < 8; i++) r[i] = float(a[i]); return r; }
static inline F8 f8_to_float(H8 a) { return half_to_float(a); }
}
