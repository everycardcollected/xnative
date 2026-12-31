#include <MetalPerformancePrimitives/MetalPerformancePrimitives.h>
// One 3x3 layer of AMD's network as one compact program (layers.py reads the numbers out of AMD's step). The hardware's own registers hold the sums from the first
// product to the last: in arrays picked by a running number they would take most of the time.
// WIDE pixels beside each other, KIN blocks of 16 channels read, the group makes KOUT blocks. All distances in bytes. A row is a pixel, a column a channel.
#if XN_FRESH   // the sums handed over to a new register block for every product
#define XN_RUN(l, r, t) { auto n = t; for (ushort i = 0; i < N; i++) n[i] = t[i]; op.run(l, r, n); for (ushort i = 0; i < N; i++) t[i] = n[i]; }
#else
#define XN_RUN(l, r, t) op.run(l, r, t);
#endif
struct Layer { uint in, in_x, in_y, in_z, out, out_x, out_y, out_z, weights, bias, size, depth; bool add; float below; };   // below: what is left of a number under 0
static inline uint xn_col(uint lane, ushort i) { return 4u * (lane & 1u) + 8u * ((lane >> 3) & 1u) + (i & 3u); }
static inline uint xn_row(uint lane, ushort i) { return ((lane & 7u) >> 1) + 4u * (lane >> 4) + 8u * (i >> 2); }
template <int WIDE, int KIN, int KOUT> static inline void xn_layer(thread const Layer &l, device uint *wb, device uint *sb, constant uint4 *sizes, uint3 g, uint lane) {
    using namespace mpp::tensor_ops; using namespace metal;
    typedef tensor<device half, dextents<int, 2>, tensor_inline> T;
    constexpr auto what = matmul2d_descriptor(WIDE, 16, 16, false, true, false, matmul2d_descriptor::mode::multiply_accumulate);
    matmul2d<what, execution_simdgroup> op;
    device uchar *w = (device uchar *)wb, *s = (device uchar *)sb;
    const uint3 at = g * uint3(WIDE, 1, 16 * KOUT); constexpr ushort N = WIDE / 2;
    const device uchar *from = s + l.in + at.x * l.in_x + at.y * l.in_y;
#if XN_FORM == 0   // the pixels of the lane are loaded by hand once and used for every block made
    auto left = op.template get_left_input_cooperative_tensor<half, half, float>(); typedef remove_addrspace_t<decltype(left)> Left;
#else              // the hardware reads the pixels itself
    typedef T Left;
#endif
    auto t0 = op.template get_destination_cooperative_tensor<Left, T, float>(); auto t1 = t0, t2 = t0, t3 = t0;
#define EACH(F) F(0) if (KOUT > 1) { F(1) } if (KOUT > 2) { F(2) } if (KOUT > 3) { F(3) }
#define START(b) { const float4 v = *(device float4 *)(w + l.bias + 4u * (at.z + 16u * b + xn_col(lane, 0))); for (ushort i = 0; i < N; i++) t##b[i] = v[i & 3]; }
    EACH(START)
    for (uint k = 0; k < KIN; k++) for (uint y = 0; y < 3; y++) for (uint x = 0; x < 3; x++) {
        const device uchar *p = from + k * l.in_z + y * l.in_y + x * l.in_x; device uchar *q = w + l.weights + 512u * x + 1536u * y + 4608u * k + 4608u * KIN * (at.z / 16u);
#if XN_FORM == 0
        p += xn_row(lane, 0) * l.in_x + 2u * xn_col(lane, 0);
        for (ushort j = 0; j < N; j += 4) { const half4 v = *(const device half4 *)(p + 2u * j * l.in_x); for (ushort i = 0; i < 4; i++) left[j + i] = v[i]; }
#else
        T left((device half *)p, dextents<int, 2>(16, WIDE), array<int, 2>{1, int(l.in_x / 2)});
#endif
#define RUN(b) { T right((device half *)(q + 4608u * KIN * b), dextents<int, 2>(16, 16), array<int, 2>{1, 16}); XN_RUN(left, right, t##b) }
        EACH(RUN)
    }
    const uint2 size = sizes[l.size].xy; const uint far = xn_row(lane, 0) * l.in_x + 2u * xn_col(lane, 0), out = l.out + l.out_x + l.out_y + at.x * l.out_x + at.y * l.out_y + xn_row(lane, 0) * l.out_x + 2u * xn_col(lane, 0);
#define END(b) for (ushort j = 0; j < N; j += 4) { \
        float4 v = float4(t##b[j], t##b[j + 1], t##b[j + 2], t##b[j + 3]); const uint z = at.z / 16u + b; \
        if (l.add) v += float4(*(const device half4 *)(from + l.in_x + l.in_y + z * l.in_z + far + 2u * j * l.in_x)); \
        v = select(v * l.below, v, v > 0.0f); \
        if (at.y >= size.y || at.x + xn_row(lane, j) >= size.x || (l.depth % 16u == 8u && z * 16u + 16u > l.depth && xn_col(lane, 0) >= 8u)) v = 0; \
        *(device half4 *)(s + out + z * l.out_z + 2u * j * l.out_x) = half4(v); }
    EACH(END)
}
// The repeated block of the picture part, in AMD's 8-bit numbers: a 3x3 layer over the first CONV blocks of 16 channels, the other channels as they are; a layer from C to
// E blocks, nothing under 0; one back to C; the old values added. in and out have the same distances.
struct Block { uint in, x, y, z, out, conv, conv_bias, up, up_bias, down, down_bias, size, depth; };
static inline float4 xn_f8(float4 v) {   // to the nearest 8-bit number (4 bits exponent, 3 bits mantissa), ties to even, at most 448
    const float4 a = min(fabs(v), 448.0f); uint4 u = as_type<uint4>(a); u = (u + 0x7ffffu + ((u >> 20) & 1u)) & ~0xfffffu;
    return copysign(select(as_type<float4>(u), rint(a * 512.0f) * 0.001953125f, a < 0.015625f), v);
}
static inline half4 xn_f8_from(uint x) { const uint4 b = (uint4(x) >> uint4(0, 8, 16, 24)) & 255u; const half4 v = as_type<half4>(ushort4((b & 127u) << 7)) * 256.0h; return select(v, -v, b > 127u); }
static inline uint xn_f8_bits(half4 v) { const uint4 b = uint4(as_type<ushort4>(half4(fabs(v) * 0.00390625h)) >> 7) | (uint4(as_type<ushort4>(v) >> 15) << 7); return b.x | b.y << 8 | b.z << 16 | b.w << 24; }
template <int WIDE, int C, int CONV, int E, bool KEEP = false> static inline void xn_block(thread const Block &l, device uint *wb, device uint *sb, constant uint4 *sizes, uint3 g, uint lane, thread half4 *last = nullptr) {   // KEEP: the result stays in last, for a layer that doubles it
    using namespace mpp::tensor_ops; using namespace metal;
    typedef tensor<device metal_fp8_e4m3_format, dextents<int, 2>, tensor_inline> W; typedef typename W::data_handle_type At;
    constexpr auto what = matmul2d_descriptor(WIDE, 16, 16, false, true, false, matmul2d_descriptor::mode::multiply_accumulate);
    matmul2d<what, execution_simdgroup> op; constexpr ushort N = WIDE / 2;
    device uchar *w = (device uchar *)wb, *s = (device uchar *)sb;
    const uint2 at = g.xy * uint2(WIDE, 1); const uint row = xn_row(lane, 0), col = xn_col(lane, 0), from = l.in + at.x * l.x + at.y * l.y;
    auto left = op.template get_left_input_cooperative_tensor<half, metal_fp8_e4m3_format, float>(); auto sum = op.template get_destination_cooperative_tensor<remove_addrspace_t<decltype(left)>, W, float>();
    half4 pix[C][N / 4], mid[E][N / 4]; float4 more[C][N / 4];
#define XN_LEFT(v) for (ushort j = 0; j < N; j += 4) for (ushort i = 0; i < 4; i++) left[j + i] = (v)[j / 4][i];
#define XN_BIAS(b) { const float4 v = *(device float4 *)(w + (b) + 4u * col); for (ushort i = 0; i < N; i++) sum[i] = v[i & 3]; }
#define XN_MUL(p) { W right((At)(w + (p)), dextents<int, 2>(16, 16), array<int, 2>{1, 16}); XN_RUN(left, right, sum) }
#define XN_SUM(j) float4(sum[j], sum[j + 1], sum[j + 2], sum[j + 3])
    for (ushort k = 0; k < C; k++) for (ushort j = 0; j < N / 4; j++) pix[k][j] = xn_f8_from(*(device uint *)(s + from + l.x + l.y + k * l.z + (row + 8u * j) * l.x + col));
    for (ushort k = 0; k < C; k++) for (ushort j = 0; j < N / 4; j++) more[k][j] = float4(pix[k][j]);
    half4 first[CONV][N / 4];
    for (ushort o = 0; o < CONV; o++) {
        XN_BIAS(l.conv_bias + 64u * o)
        for (ushort k = 0; k < CONV; k++) for (ushort y = 0; y < 3; y++) for (ushort x = 0; x < 3; x++) {
            half4 v[N / 4]; for (ushort j = 0; j < N / 4; j++) v[j] = xn_f8_from(*(device uint *)(s + from + x * l.x + y * l.y + k * l.z + (row + 8u * j) * l.x + col));
            XN_LEFT(v) XN_MUL(l.conv + 256u * x + 768u * y + 2304u * k + 2304u * CONV * o) }
        for (ushort j = 0; j < N / 4; j++) first[o][j] = half4(xn_f8(XN_SUM(4 * j)));
    }
    for (ushort o = 0; o < CONV; o++) for (ushort j = 0; j < N / 4; j++) pix[o][j] = first[o][j];
    for (ushort o = 0; o < E; o++) {
        XN_BIAS(l.up_bias + 64u * o) for (ushort k = 0; k < C; k++) { XN_LEFT(pix[k]) XN_MUL(l.up + 256u * k + 256u * C * o) }
        for (ushort j = 0; j < N / 4; j++) mid[o][j] = half4(xn_f8(max(XN_SUM(4 * j), 0.0f)));
    }
    const uint2 size = sizes[l.size].xy;
    for (ushort o = 0; o < C; o++) {
        XN_BIAS(l.down_bias + 64u * o) for (ushort k = 0; k < E; k++) { XN_LEFT(mid[k]) XN_MUL(l.down + 256u * k + 256u * E * o) }
        for (ushort j = 0; j < N / 4; j++) {
            float4 v = XN_SUM(4 * j) + more[o][j]; if (KEEP) { last[o * (N / 4) + j] = half4(xn_f8(v)); continue; }
            if (at.y >= size.y || at.x + row + 8u * j >= size.x || (l.depth % 16u == 8u && o * 16u + 16u > l.depth && col >= 8u)) v = 0;
            *(device uint *)(s + l.out + l.x + l.y + (at.x + row + 8u * j) * l.x + at.y * l.y + o * l.z + col) = xn_f8_bits(half4(xn_f8(v))); }
    }
}
