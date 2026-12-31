// The layers that halve (2x2 pixels to one) or double (one to 2x2) a table, and the last layer of the picture part. Needs layers.h. All distances in bytes.
// IN8, OUT8: AMD's 8-bit numbers instead of halves. The weights of the two directions lie the same way: 16 inputs beside each other, place x + 2y, then blocks.
struct Scale { uint in, in_x, in_y, in_z, out, out_x, out_y, out_z, weights, bias, size, depth; float below; };
template <bool F8> struct xn_num { typedef half T; }; template <> struct xn_num<true> { typedef metal_fp8_e4m3_format T; };
template <bool F8> static inline half4 xn_get(device uchar *p) { if (F8) return xn_f8_from(*(device uint *)p); return *(device half4 *)p; }
template <bool F8> static inline void xn_put(device uchar *p, float4 v) { if (F8) *(device uint *)p = xn_f8_bits(half4(xn_f8(v))); else *(device half4 *)p = half4(v); }
static inline float4 xn_cut(float4 v, uint2 at, uint2 size, uint z, uint depth, uint col) { return (any(at >= size) || (depth % 16u == 8u && z * 16u + 16u > depth && col >= 8u)) ? float4(0) : v; }
#define XN_SCALE_HEAD(WIDE, IN8) using namespace mpp::tensor_ops; using namespace metal; \
    typedef typename xn_num<IN8>::T Num; typedef tensor<device Num, dextents<int, 2>, tensor_inline> W; typedef typename W::data_handle_type At; \
    constexpr auto what = matmul2d_descriptor(WIDE, 16, 16, false, true, false, matmul2d_descriptor::mode::multiply_accumulate); \
    matmul2d<what, execution_simdgroup> op; constexpr ushort N = WIDE / 2; constexpr uint SI = IN8 ? 1 : 2, BLOCK = IN8 ? 256 : 512; \
    device uchar *w = (device uchar *)wb, *s = (device uchar *)sb; const uint row = xn_row(lane, 0), col = xn_col(lane, 0); \
    auto left = op.template get_left_input_cooperative_tensor<half, Num, float>(); typedef remove_addrspace_t<decltype(left)> Left;
template <int WIDE, int KIN, int KOUT, bool IN8, bool OUT8> static inline void xn_down(thread const Scale &l, device uint *wb, device uint *sb, constant uint4 *sizes, uint3 g, uint lane) {
    XN_SCALE_HEAD(WIDE, IN8)
    const uint3 at = g * uint3(WIDE, 1, KOUT); const uint from = l.in + l.in_x + l.in_y + 2u * (at.x + row) * l.in_x + 2u * at.y * l.in_y + SI * col; constexpr uint SO = OUT8 ? 1 : 2;
    auto t0 = op.template get_destination_cooperative_tensor<Left, W, float>(); auto t1 = t0, t2 = t0, t3 = t0;
#define START2(b) { const float4 v = *(device float4 *)(w + l.bias + 64u * (at.z + b) + 4u * col); for (ushort i = 0; i < N; i++) t##b[i] = v[i & 3]; }
    EACH(START2)
    for (uint k = 0; k < KIN; k++) for (uint y = 0; y < 2; y++) for (uint x = 0; x < 2; x++) {
        for (ushort j = 0; j < N; j += 4) { const half4 v = xn_get<IN8>(s + from + x * l.in_x + y * l.in_y + k * l.in_z + 4u * j * l.in_x); for (ushort i = 0; i < 4; i++) left[j + i] = v[i]; }
#define RUN2(b) { W right((At)(w + l.weights + BLOCK * (x + 2u * y + 4u * k + 4u * KIN * (at.z + b))), dextents<int, 2>(16, 16), array<int, 2>{1, 16}); op.run(left, right, t##b); }
        EACH(RUN2)
    }
    const uint2 size = sizes[l.size].xy;
#define END2(b) for (ushort j = 0; j < N; j += 4) { \
        float4 v = float4(t##b[j], t##b[j + 1], t##b[j + 2], t##b[j + 3]); v = select(v * l.below, v, v > 0.0f); const uint2 p = uint2(at.x + row + 2u * j, at.y); \
        xn_put<OUT8>(s + l.out + (p.x + 1u) * l.out_x + (p.y + 1u) * l.out_y + (at.z + b) * l.out_z + SO * col, xn_cut(v, p, size, at.z + b, l.depth, col)); }
    EACH(END2)
}
// pix: the lane's numbers of every block read. One product for each of the 2x2 places and block made. old: a table of the size made that is added (0: none).
template <int WIDE, int KIN, int KOUT, bool IN8, bool OUT8, int TURN> static inline void xn_up_from(thread const Scale &l, thread half4 (&pix)[KIN][WIDE / 8], uint old, device uint *wb, device uint *sb, constant uint4 *sizes, uint2 at, uint z0, uint lane) {
    XN_SCALE_HEAD(WIDE, IN8)
    auto sum = op.template get_destination_cooperative_tensor<Left, W, float>(); constexpr uint SO = OUT8 ? 1 : 2; const uint2 size = sizes[l.size].xy;
    for (uint o = z0; o < z0 + KOUT; o++) for (uint y = 0; y < 2; y++) for (uint x = 0; x < 2; x++) {
        const float4 start = *(device float4 *)(w + l.bias + 64u * o + 4u * col); for (ushort i = 0; i < N; i++) sum[i] = start[i & 3];
        for (uint k = 0; k < KIN; k++) {
            for (ushort j = 0; j < N; j += 4) for (ushort i = 0; i < 4; i++) left[j + i] = pix[k][j / 4][i];
            // TURN (the number of blocks made in all): all blocks read lie beside each other in one row of the weights
            const uint q = TURN ? SI * 16u * (k + 16u * KIN * (o + uint(TURN) * (x + 2u * y))) : BLOCK * (x + 2u * y + 4u * k + 4u * KIN * o);
            W right((At)(w + l.weights + q), dextents<int, 2>(16, 16), array<int, 2>{1, TURN ? 16 * KIN : 16}); op.run(left, right, sum);
        }
        for (ushort j = 0; j < N; j += 4) {
            const uint2 p = uint2(2u * (at.x + row + 2u * j) + x, 2u * at.y + y); device uchar *to = s + (p.x + 1u) * l.out_x + (p.y + 1u) * l.out_y + o * l.out_z + SO * col;
            float4 v = float4(sum[j], sum[j + 1], sum[j + 2], sum[j + 3]); if (l.below != 1.0f) v = select(v * l.below, v, v > 0.0f);
            if (old != ~0u) v += float4(xn_get<OUT8>(to + old));
            xn_put<OUT8>(to + l.out, xn_cut(v, p, size, o, l.depth, col));
        }
    }
}
template <int WIDE, int KIN, int KOUT, bool IN8, bool OUT8> static inline void xn_up(thread const Scale &l, device uint *wb, device uint *sb, constant uint4 *sizes, uint3 g, uint lane) {
    const uint2 at = g.xy * uint2(WIDE, 1); const uint row = xn_row(lane, 0), col = xn_col(lane, 0); half4 pix[KIN][WIDE / 8]; device uchar *s = (device uchar *)sb;
    for (ushort k = 0; k < KIN; k++) for (ushort j = 0; j < WIDE / 8; j++) pix[k][j] = xn_get<IN8>(s + l.in + (at.x + row + 8u * j + 1u) * l.in_x + (at.y + 1u) * l.in_y + k * l.in_z + (IN8 ? 1 : 2) * col);
    xn_up_from<WIDE, KIN, KOUT, IN8, OUT8, 0>(l, pix, ~0u, wb, sb, sizes, at, g.z * KOUT, lane);
}
// The last layer: 3x3, two blocks to five numbers, and those as shares that add up to 1. Twelve bytes a pixel.
static inline void xn_shares(uint in, uint in_x, uint in_y, uint in_z, uint out, uint out_x, uint out_y, uint weights, uint bias, uint size_at, uint far, device uint *wb, device uint *sb, constant uint4 *sizes, uint3 g, uint lane) {
    XN_SCALE_HEAD(32, false)
    auto sum = op.template get_destination_cooperative_tensor<Left, W, float>(); const uint2 at = g.xy * uint2(32, 1);
    { const float4 v = *(device float4 *)(w + bias + 4u * col); for (ushort i = 0; i < N; i++) sum[i] = v[i & 3]; }
    for (uint k = 0; k < 2; k++) for (uint y = 0; y < 3; y++) for (uint x = 0; x < 3; x++) {
        for (ushort j = 0; j < N; j += 4) { const half4 v = *(device half4 *)(s + in + (at.x + row + 2u * j + x) * in_x + (at.y + y) * in_y + k * in_z + 2u * col); for (ushort i = 0; i < 4; i++) left[j + i] = v[i]; }
        W right((At)(w + weights + 512u * x + 1536u * y + 4608u * k), dextents<int, 2>(16, 16), array<int, 2>{1, 16}); op.run(left, right, sum);
    }
    const uint2 size = sizes[size_at].xy;
    for (ushort j = 0; j < N; j += 4) {   // the lane beside this one has the numbers 4 to 7 of the same pixels
        const uint2 p = uint2(at.x + row + 2u * j, at.y); half4 a = any(p >= size) ? half4(0) : half4(float4(sum[j], sum[j + 1], sum[j + 2], sum[j + 3])); half b = simd_shuffle_xor(a.x, 1);
        if (col != 0u) continue;
        const half top = max(max(max(a.x, a.y), max(a.z, a.w)), max(b, 0.0h)); const float4 e = exp(float4(a - top)); const float f = exp(float(b - top)), one = 1.0f / (e.x + e.y + e.z + e.w + f);
        const half4 r = p.x >= far ? half4(0) : half4(e * one); const half q = p.x >= far ? 0.0h : half(f * one); device uint *to = (device uint *)(s + out + (p.x + 1u) * out_x + (p.y + 1u) * out_y);
        to[0] = as_type<uint>(r.xy); to[1] = as_type<uint>(r.zw); to[2] = as_type<uint>(half2(q, 0.0h));
    }
}
// A 3x3 layer that makes one block, its products spread over SPLIT groups of lanes and added up by the first: for the smallest tables, where one group alone takes too long.
template <int WIDE, int KIN, int SPLIT> static inline void xn_layer_split(thread const Layer &l, device uint *wb, device uint *sb, constant uint4 *sizes, threadgroup float4 *part, uint3 g, uint lane, uint which) {
    XN_SCALE_HEAD(WIDE, false)
    auto sum = op.template get_destination_cooperative_tensor<Left, W, float>(); const uint2 at = g.xy * uint2(WIDE, 1); const uint from = l.in + (at.x + row) * l.in_x + at.y * l.in_y + 2u * col;
    { const float4 v = which ? float4(0) : *(device float4 *)(w + l.bias + 64u * g.z + 4u * col); for (ushort i = 0; i < N; i++) sum[i] = v[i & 3]; }
    for (uint k = which * (KIN / SPLIT); k < (which + 1) * (KIN / SPLIT); k++) for (uint y = 0; y < 3; y++) for (uint x = 0; x < 3; x++) {
        for (ushort j = 0; j < N; j += 4) { const half4 v = *(device half4 *)(s + from + x * l.in_x + y * l.in_y + k * l.in_z + 2u * j * l.in_x); for (ushort i = 0; i < 4; i++) left[j + i] = v[i]; }
        W right((At)(w + l.weights + 512u * x + 1536u * y + 4608u * k + 4608u * KIN * g.z), dextents<int, 2>(16, 16), array<int, 2>{1, 16}); op.run(left, right, sum);
    }
    if (which) for (ushort j = 0; j < N / 4; j++) part[((which - 1u) * (N / 4) + j) * 32u + lane] = float4(sum[4 * j], sum[4 * j + 1], sum[4 * j + 2], sum[4 * j + 3]);
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (which) return;
    const uint2 size = sizes[l.size].xy;
    for (ushort j = 0; j < N / 4; j++) {
        float4 v = float4(sum[4 * j], sum[4 * j + 1], sum[4 * j + 2], sum[4 * j + 3]); for (ushort o = 0; o < SPLIT - 1; o++) v += part[(o * (N / 4) + j) * 32u + lane];
        if (l.add) v += float4(*(device half4 *)(s + from + l.in_x + l.in_y + g.z * l.in_z + 8u * j * l.in_x));
        const uint2 p = uint2(at.x + row + 8u * j, at.y);
        *(device half4 *)(s + l.out + (p.x + 1u) * l.out_x + (p.y + 1u) * l.out_y + g.z * l.out_z + 2u * col) = half4(xn_cut(select(v * l.below, v, v > 0.0f), p, size, g.z, l.depth, col));
    }
}
