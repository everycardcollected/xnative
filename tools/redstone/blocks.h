// The repeated block of the picture part once more (see xn_block in layers.h), with every block of 16 channels in registers of its own: each is laid into the hardware's
// form once and then used for all the products that need it. C at most 4, E at most 8, CONV 1 or 2.
// UP: the result is not written but doubled at once (one to 2x2, three blocks made, an older table added), from registers again.
template <int WIDE, int C, int CONV, int E, bool UP = false> static inline void xn_block2(thread const Block &l, device uint *wb, device uint *sb, constant uint4 *sizes, uint3 g, uint lane, thread const Scale *m = nullptr) {
    XN_SCALE_HEAD(WIDE, true)
    const uint2 at = g.xy * uint2(WIDE, 1), size = sizes[l.size].xy; if (at.x >= size.x) return;   // AMD counts groups of 16 pixels: with 32 the later ones have nothing to do
    const uint from = l.in + at.x * l.x + at.y * l.y; auto none = op.template get_destination_cooperative_tensor<Left, W, float>(); typedef remove_addrspace_t<decltype(none)> Sum;
#define ALL8(F) F(0) F(1) F(2) F(3) F(4) F(5) F(6) F(7)
#define ALL4(F) F(0) F(1) F(2) F(3)
#define FILL(r, v) for (ushort j = 0; j < N / 4; j++) { const half4 n = (v); for (ushort i = 0; i < 4; i++) r[4 * j + i] = n[i]; }
#define FROM(s, b) { const float4 v = *(device float4 *)(w + (b) + 4u * col); for (ushort i = 0; i < N; i++) s[i] = v[i & 3]; }
#define BY(r, s, p) { W right((At)(w + (p)), dextents<int, 2>(16, 16), array<int, 2>{1, 16}); op.run(r, right, s); }
#define FOUR(s) float4(s[4 * j], s[4 * j + 1], s[4 * j + 2], s[4 * j + 3])
    half4 old[C][N / 4];
    for (ushort k = 0; k < C; k++) for (ushort j = 0; j < N / 4; j++) old[k][j] = xn_f8_from(*(device uint *)(s + from + l.x + l.y + k * l.z + (row + 8u * j) * l.x + col));
    Left a0, a1, a2, a3, b0, b1, b2, b3, b4, b5, b6, b7, c0, c1, c2, c3;
    { Sum s0, s1; FROM(s0, l.conv_bias) if (CONV > 1) FROM(s1, l.conv_bias + 64u)
      for (ushort k = 0; k < CONV; k++) for (ushort y = 0; y < 3; y++) for (ushort x = 0; x < 3; x++) {
          Left r; FILL(r, xn_f8_from(*(device uint *)(s + from + x * l.x + y * l.y + k * l.z + (row + 8u * j) * l.x + col)))
          const uint p = l.conv + 256u * x + 768u * y + 2304u * k; BY(r, s0, p) if (CONV > 1) BY(r, s1, p + 2304u * CONV) }
      FILL(a0, half4(xn_f8(FOUR(s0)))) if (CONV > 1) FILL(a1, half4(xn_f8(FOUR(s1)))) }
#define REST(k) if (k >= CONV && k < C) FILL(a##k, old[k][j])
    ALL4(REST)
#define ADDUP(k) if (k < C) BY(a##k, sum, l.up + 256u * k + 256u * C * o)
#define UP(e) if (e < E) { const uint o = e; Sum sum; FROM(sum, l.up_bias + 64u * o) ALL4(ADDUP) FILL(b##e, half4(xn_f8(max(FOUR(sum), 0.0f)))) }
    ALL8(UP)
#define ADDDOWN(k) if (k < E) BY(b##k, sum, l.down + 256u * k + 256u * E * o)
    for (uint o = 0; o < C; o++) {
        Sum sum; FROM(sum, l.down_bias + 64u * o) ALL8(ADDDOWN)
#define HOLD(k) if (UP && o == k) FILL(c##k, half4(xn_f8(FOUR(sum) + float4(old[k][j]))))
        ALL4(HOLD)
        if (UP) continue;
        for (ushort j = 0; j < N / 4; j++) {
            const float4 v = FOUR(sum) + float4(old[o][j]);
            const uint2 p = uint2(at.x + row + 8u * j, at.y); xn_put<true>(s + l.out + (p.x + 1u) * l.x + (p.y + 1u) * l.y + o * l.z + col, xn_cut(v, p, size, o, l.depth, col)); }
    }
    if (!UP) return;
    const uint2 big = sizes[m->size].xy;
#define DOUBLE(k) { W right((At)(w + m->weights + 16u * (k##u + 64u * (o + 3u * (x + 2u * y)))), dextents<int, 2>(16, 16), array<int, 2>{1, 64}); op.run(c##k, right, sum); }
    for (uint o = 0; o < 3; o++) for (uint y = 0; y < 2; y++) for (uint x = 0; x < 2; x++) {
        Sum sum; FROM(sum, m->bias + 64u * o) ALL4(DOUBLE)
        for (ushort j = 0; j < N / 4; j++) {
            const uint2 p = uint2(2u * (at.x + row + 8u * j) + x, 2u * at.y + y); device uchar *to = s + (p.x + 1u) * m->out_x + (p.y + 1u) * m->out_y + o * m->out_z + col;
            xn_put<true>(to + m->out, xn_cut(FOUR(sum) + float4(xn_get<true>(to)), p, big, o, m->depth, col));
        }
    }
}
