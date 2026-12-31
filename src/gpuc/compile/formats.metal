// Typed elements. A format is the 7 bits of the RDNA 2 "Buffer Image Format" table.
// Layout: 0 none, 1: 8, 2: 16, 3: 8_8, 4: 32, 5: 16_16, 6: 10_11_11, 7: 11_11_10, 8: 10_10_10_2, 9: 2_10_10_10, 10: 8888, 11: 32_32, 12: 16161616, 13: 96, 14: 128
// Number: 0 unorm 1 snorm 2 uscaled 3 sscaled 4 uint 5 sint 6 float
inline uint2 g_format(uint f) {
  return f == 0u || f > 77u || (f >= 30u && f < 36u) || (f >= 37u && f < 43u) || f == 46u || f == 47u ? uint2(0, 0) : f < 7u ? uint2(1, f - 1) : f < 14u ? uint2(2, f - 7) : f < 20u ? uint2(3, f - 14) : f < 23u ? uint2(4, f - 16) : f < 30u ? uint2(5, f - 23)
    : f < 37u ? uint2(6, f - 30) : f < 44u ? uint2(7, f - 37) : f < 50u ? uint2(8, f - 44) : f < 56u ? uint2(9, f - 50) : f < 62u ? uint2(10, f - 56) : f < 65u ? uint2(11, f - 58)
    : f < 72u ? uint2(12, f - 65) : f < 75u ? uint2(13, f - 68) : uint2(14, f - 71);
}
inline uint g_formatBytes(uint l) { return l == 0u ? 0u : l == 1u ? 1u : l < 4u ? 2u : l < 11u ? 4u : l < 13u ? 8u : l == 13u ? 12u : 16u; }
inline uint4 g_formatBits(uint l) {
  return l == 1u ? uint4(8, 0, 0, 0) : l == 2u ? uint4(16, 0, 0, 0) : l == 3u ? uint4(8, 8, 0, 0) : l == 4u ? uint4(32, 0, 0, 0) : l == 5u ? uint4(16, 16, 0, 0) : l == 6u ? uint4(11, 11, 10, 0)
    : l == 7u ? uint4(10, 11, 11, 0) : l == 8u ? uint4(2, 10, 10, 10) : l == 9u ? uint4(10, 10, 10, 2) : l == 10u ? uint4(8) : l == 11u ? uint4(32, 32, 0, 0) : l == 12u ? uint4(16) : l == 13u ? uint4(32, 32, 32, 0) : l == 14u ? uint4(32) : uint4(0);
}
inline float g_ratio(float x, float d) { float r = 1.0f / d, q = x * r; return fma(fma(-q, d, x), r, q); } // x / d, rounded once
inline float g_small(uint v, uint bits) { // an unsigned float of 10 or 11 bits
  uint m = bits - 5u, e = v >> m, f = v & ((1u << m) - 1u);
  return e == 31u ? as_type<float>(0x7f800000u | f << (23u - m)) : e ? as_type<float>((e + 112u) << 23 | f << (23u - m)) : float(f) * as_type<float>((127u - 14u - m) << 23);
}
inline uint g_decode1(uint v, uint bits, uint num) {
  if (!bits) return 0u;
  uint top = bits >= 32u ? ~0u : (1u << bits) - 1u;
  int s = int(v << ((32u - bits) & 31u)) >> ((32u - bits) & 31u);
  switch (num) {
  case 0: return as_type<uint>(g_ratio(float(v), float(top)));
  case 1: return as_type<uint>(max(g_ratio(float(s), float(top >> 1)), -1.0f));
  case 2: return as_type<uint>(float(v));
  case 3: return as_type<uint>(float(s));
  case 4: return v;
  case 5: return uint(s);
  default: return bits == 32u ? v : bits == 16u ? as_type<uint>(float(as_type<half>(ushort(v)))) : as_type<uint>(g_small(v, bits));
  }
}
inline uint4 g_split(uint l, uint4 w) { // the components' bits
  switch (l) {
  case 1: return uint4(w.x & 255u, 0, 0, 0);
  case 2: return uint4(w.x & 65535u, 0, 0, 0);
  case 3: return uint4(w.x & 255u, w.x >> 8 & 255u, 0, 0);
  case 5: return uint4(w.x & 65535u, w.x >> 16, 0, 0);
  case 6: return uint4(w.x & 2047u, w.x >> 11 & 2047u, w.x >> 22, 0);
  case 7: return uint4(w.x & 1023u, w.x >> 10 & 2047u, w.x >> 21, 0);
  case 8: return uint4(w.x & 3u, w.x >> 2 & 1023u, w.x >> 12 & 1023u, w.x >> 22);
  case 9: return uint4(w.x & 1023u, w.x >> 10 & 1023u, w.x >> 20 & 1023u, w.x >> 30);
  case 10: return uint4(w.x & 255u, w.x >> 8 & 255u, w.x >> 16 & 255u, w.x >> 24);
  case 12: return uint4(w.x & 65535u, w.x >> 16, w.y & 65535u, w.y >> 16);
  default: return w;
  }
}
// dst_sel of a buffer descriptor: 0, 1, then the components; a missing component is 0
inline uint g_select(uint s, uint4 v, bool integer) { return s >= 4u ? v[s - 4u] : s == 1u ? (integer ? 1u : 0x3f800000u) : 0u; }
inline uint4 g_fetch(uint format, uint sel, thread const Buf &b, uint want, constant gpuEnv &w) {
  uint2 f = g_format(format);
  uint n = g_formatBytes(f.x);
  bool in = n != 0u && (b.first || n <= b.room), whole = f.y == 4u || f.y == 5u;
  uint4 raw = 0u, v = 0u;
  if (in) {
    if (n == 1u) raw.x = *(device const uchar *)g_host(b.at, w);
    else if (n == 2u) raw.x = *(device const ushort *)g_host(b.at & ~1ul, w);
    else for (uint k = 0; k < n / 4u; k++) raw[k] = g_word(b.at + k * b.step, w);
    uint4 c = g_split(f.x, raw), bits = g_formatBits(f.x);
    for (uint k = 0; k < 4u; k++) v[k] = g_decode1(c[k], bits[k], f.y);
    if (!bits.w) v.w = whole ? 1u : 0x3f800000u;
  }
  return uint4(g_select(sel & 7u, v, whole), want > 1u ? g_select(sel >> 3 & 7u, v, whole) : 0u, want > 2u ? g_select(sel >> 6 & 7u, v, whole) : 0u, want > 3u ? g_select(sel >> 9 & 7u, v, whole) : 0u);
}
inline uint g_toSmall(float x, uint bits) { // to an unsigned float of 10 or 11 bits, to nearest even; a negative is 0
  uint m = bits - 5u, u = as_type<uint>(x), e = u >> 23 & 255u, f = u & 0x7fffffu;
  if (e == 255u && f) return 31u << m | 1u << (m - 1u);
  if (u >> 31) return 0u;
  if (e == 255u) return 31u << m;
  int x5 = int(e) - 112;
  uint full = f | 0x800000u, shift = 23u - m;
  if (x5 <= 0) { if (x5 < -int(m) - 1) return 0u; shift += uint(1 - x5); x5 = 0; } else full = f | uint(x5) << 23;
  uint r = full >> shift, rest = full & ((1u << shift) - 1u), mid = 1u << (shift - 1u);
  r += rest > mid || (rest == mid && (r & 1u)) ? 1u : 0u;
  return min(r, 31u << m);
}
inline uint g_encode1(uint v, uint bits, uint num) {
  if (!bits) return 0u;
  uint top = bits >= 32u ? ~0u : (1u << bits) - 1u;
  float x = as_type<float>(v);
  switch (num) {
  case 0: return uint(rint(g_sat(x) * float(top)));
  case 1: return uint(int(rint((x != x ? 0.0f : clamp(x, -1.0f, 1.0f)) * float(top >> 1)))) & top;
  case 2: return min(g_f2u(x), top);
  case 3: return uint(clamp(g_f2i(x), -int(top >> 1) - 1, int(top >> 1))) & top;
  case 4: return min(v, top);
  case 5: return bits == 32u ? v : uint(clamp(int(v), -int(top >> 1) - 1, int(top >> 1))) & top;
  default: return bits == 32u ? v : bits == 16u ? uint(as_type<ushort>(half(x))) : g_toSmall(x, bits);
  }
}
inline void g_put(uint format, uint sel, uint4 v, thread const Buf &b, constant gpuEnv &w) {
  uint2 f = g_format(format);
  uint n = g_formatBytes(f.x);
  if (n == 0u || !(b.first || n <= b.room)) return;
  uint4 bits = g_formatBits(f.x), c = 0u, x = 0u;
  for (uint k = 0; k < 4u; k++) for (uint s = 0; s < 4u; s++) if ((sel >> (3u * s) & 7u) == 4u + k) { x[k] = v[s]; break; } // dst_sel the other way
  for (uint k = 0; k < 4u; k++) c[k] = g_encode1(x[k], bits[k], f.y);
  uint4 r = c;
  switch (f.x) {
  case 3: r.x = c.x | c.y << 8; break;
  case 5: r.x = c.x | c.y << 16; break;
  case 6: r.x = c.x | c.y << 11 | c.z << 22; break;
  case 7: r.x = c.x | c.y << 10 | c.z << 21; break;
  case 8: r.x = c.x | c.y << 2 | c.z << 12 | c.w << 22; break;
  case 9: r.x = c.x | c.y << 10 | c.z << 20 | c.w << 30; break;
  case 10: r.x = c.x | c.y << 8 | c.z << 16 | c.w << 24; break;
  case 12: r.xy = uint2(c.x | c.y << 16, c.z | c.w << 16); break;
  }
  if (n == 1u) { ulong p = g_host_put(b.at, w); if (p) *(device uchar *)p = uchar(r.x); }
  else if (n == 2u) { ulong p = g_host_put(b.at & ~1ul, w); if (p) *(device ushort *)p = ushort(r.x); }
  else for (uint k = 0; k < n / 4u; k++) { ulong p = g_host_put((b.at + k * b.step) & ~3ul, w); if (p) *(device uint *)p = r[k]; }
}
// 16-bit forms of a loaded component, by the format's number (0: float/norm/scaled, 1: uint, 2: sint)
inline uint g_fmt_cls(uint f) {
  uint b = 0u;
  if (__builtin_expect(f - 1u < 63u, 1)) b = uint(0x5041000008140820ul >> (f - 1u)) & 3u;
  else if (f - 69u < 8u) b = (0x92u >> (f - 69u)) & 3u;
  return (b >> 1) | ((b & 1u) << 1);
}
inline uint g_d16(uint format, uint v) { return __builtin_expect(g_fmt_cls(format) == 0u, 1) ? uint(as_type<ushort>(half(as_type<float>(v)))) : (v & 0xffffu); }
inline uint g_un16(uint format, uint v) { uint c = g_fmt_cls(format); return __builtin_expect(c == 0u, 1) ? as_type<uint>(float(as_type<half>(ushort(v)))) : c == 1u ? (v & 0xffffu) : uint(int(v << 16) >> 16); }
inline uint2 g_fetch_u2(ulong at, constant gpuEnv &w) {
#ifdef CODE
  if (__builtin_expect((at >> 40 & 0xfful) == 0xc5ul, 0)) return uint2(g_word(at, w), g_word(at + 4ul, w));
#endif
  if (__builtin_expect(g_in_aperture(at) && (uint(at) & 0x3fffffffu) <= 0x3ffffff8u, 1)) {
    const device uint *p = (const device uint *)g_host(at & ~3ul, w);
    return uint2(p[0], p[1]);
  }
  return uint2(g_word(at, w), g_word(at + 4ul, w));
}
__attribute__((noinline, pure)) uint4 g_fetchD_slow(uint format, uint sel, Buf b, uint want, constant gpuEnv &w) { return g_fetch(format, sel, b, want, w); }
__attribute__((noinline)) void g_putD_slow(uint format, uint sel, uint4 v, Buf b, constant gpuEnv &w) { g_put(format, sel, v, b, w); }
#ifndef FMT_ATTR
#define FMT_ATTR inline
#endif
#ifndef FMT_WATTR
#define FMT_WATTR FMT_ATTR
#endif
#define G_ROOB(N) if (__builtin_expect(!(b.first || (N) <= b.room), 0)) return uint4(0u)
#define G_WOOB(N) if (__builtin_expect(!(b.first || (N) <= b.room), 0)) return
#define G_W4(E) { G_WOOB(4u); ulong pa = g_host_put(b.at & ~3ul, w); if (pa) { *(device uint *)pa = (E); } return; }
#define G_W8(E0, E1) { G_WOOB(8u); if (__builtin_expect(g_in_aperture(b.at + 4ul), 1)) { ulong pa = g_host_put(b.at & ~3ul, w); if (pa) { device uint *d = (device uint *)pa; d[0] = (E0); d[1] = (E1); } return; } break; }
FMT_ATTR uint4 g_fetchD(uint format, uint sel, Buf b, uint want, constant gpuEnv &w) {
  bool id_sel = (sel == 0xfacu) || (want == 1u && (sel & 7u) == 4u) || (want == 2u && (sel & 0x3fu) == 0x2cu) || (want == 3u && (sel & 0x1ffu) == 0x1acu);
  if (__builtin_expect(b.step == 4u && id_sel, 1)) {
    switch (format) {
    case 1u: case 5u: {
      G_ROOB(1u);
#ifdef CODE
      if (__builtin_expect((b.at >> 40 & 0xfful) == 0xc5ul, 0)) return g_fetchD_slow(format, sel, b, want, w);
#endif
      uint u = uint(*(device const uchar *)g_host(b.at, w));
      return uint4(format == 1u ? as_type<uint>(g_ratio(float(u), 255.0f)) : u, 0u, 0u, want > 3u ? (format == 1u ? 0x3f800000u : 1u) : 0u);
    }
    case 7u: case 11u: case 13u: {
      G_ROOB(2u);
#ifdef CODE
      if (__builtin_expect((b.at >> 40 & 0xfful) == 0xc5ul, 0)) return g_fetchD_slow(format, sel, b, want, w);
#endif
      ushort u = *(device const ushort *)g_host(b.at & ~1ul, w);
      uint v0 = format == 13u ? as_type<uint>(float(as_type<half>(u))) : format == 7u ? as_type<uint>(g_ratio(float(u), 65535.0f)) : uint(u);
      return uint4(v0, 0u, 0u, want > 3u ? (format == 11u ? 1u : 0x3f800000u) : 0u);
    }
    case 20u: case 21u: case 22u: G_ROOB(4u); return uint4(g_word(b.at, w), 0u, 0u, want > 3u ? (format < 22u ? 1u : 0x3f800000u) : 0u);
    case 23u: { G_ROOB(4u); uint2 v = as_type<uint2>(unpack_unorm2x16_to_float(g_word(b.at, w))); return uint4(v.x, want > 1u ? v.y : 0u, 0u, want > 3u ? 0x3f800000u : 0u); }
    case 24u: { G_ROOB(4u); uint2 v = as_type<uint2>(unpack_snorm2x16_to_float(g_word(b.at, w))); return uint4(v.x, want > 1u ? v.y : 0u, 0u, want > 3u ? 0x3f800000u : 0u); }
    case 27u: { G_ROOB(4u); uint u = g_word(b.at, w); return uint4(u & 65535u, want > 1u ? (u >> 16) : 0u, 0u, want > 3u ? 1u : 0u); }
    case 28u: { G_ROOB(4u); uint u = g_word(b.at, w); return uint4(uint(int(u << 16) >> 16), want > 1u ? uint(int(u) >> 16) : 0u, 0u, want > 3u ? 1u : 0u); }
    case 29u: { G_ROOB(4u); uint2 v = as_type<uint2>(float2(as_type<half2>(g_word(b.at, w)))); return uint4(v.x, want > 1u ? v.y : 0u, 0u, want > 3u ? 0x3f800000u : 0u); }
    case 36u: { G_ROOB(4u); uint u = g_word(b.at, w); return uint4(as_type<uint>(g_small(u & 2047u, 11u)), want > 1u ? as_type<uint>(g_small(u >> 11 & 2047u, 11u)) : 0u, want > 2u ? as_type<uint>(g_small(u >> 22, 10u)) : 0u, want > 3u ? 0x3f800000u : 0u); }
    case 50u: { G_ROOB(4u); uint u = g_word(b.at, w); return as_type<uint4>(float4(g_ratio(float(u & 1023u), 1023.0f), want > 1u ? g_ratio(float(u >> 10 & 1023u), 1023.0f) : 0.0f, want > 2u ? g_ratio(float(u >> 20 & 1023u), 1023.0f) : 0.0f, want > 3u ? g_ratio(float(u >> 30), 3.0f) : 0.0f)); }
    case 54u: { G_ROOB(4u); uint u = g_word(b.at, w); return uint4(u & 1023u, want > 1u ? (u >> 10 & 1023u) : 0u, want > 2u ? (u >> 20 & 1023u) : 0u, want > 3u ? (u >> 30) : 0u); }
    case 56u: { G_ROOB(4u); uint4 v = as_type<uint4>(unpack_unorm4x8_to_float(g_word(b.at, w))); return uint4(v.x, want > 1u ? v.y : 0u, want > 2u ? v.z : 0u, want > 3u ? v.w : 0u); }
    case 57u: { G_ROOB(4u); uint4 v = as_type<uint4>(unpack_snorm4x8_to_float(g_word(b.at, w))); return uint4(v.x, want > 1u ? v.y : 0u, want > 2u ? v.z : 0u, want > 3u ? v.w : 0u); }
    case 60u: { G_ROOB(4u); uint u = g_word(b.at, w); return uint4(u & 255u, want > 1u ? (u >> 8 & 255u) : 0u, want > 2u ? (u >> 16 & 255u) : 0u, want > 3u ? (u >> 24) : 0u); }
    case 62u: case 63u: case 64u: { G_ROOB(8u); uint2 r = g_fetch_u2(b.at, w); return uint4(r.x, want > 1u ? r.y : 0u, 0u, want > 3u ? (format < 64u ? 1u : 0x3f800000u) : 0u); }
    case 65u: { G_ROOB(8u); uint2 r = g_fetch_u2(b.at, w), lo = as_type<uint2>(unpack_unorm2x16_to_float(r.x)), hi = want > 2u ? as_type<uint2>(unpack_unorm2x16_to_float(r.y)) : uint2(0u); return uint4(lo.x, want > 1u ? lo.y : 0u, want > 2u ? hi.x : 0u, want > 3u ? hi.y : 0u); }
    case 66u: { G_ROOB(8u); uint2 r = g_fetch_u2(b.at, w), lo = as_type<uint2>(unpack_snorm2x16_to_float(r.x)), hi = want > 2u ? as_type<uint2>(unpack_snorm2x16_to_float(r.y)) : uint2(0u); return uint4(lo.x, want > 1u ? lo.y : 0u, want > 2u ? hi.x : 0u, want > 3u ? hi.y : 0u); }
    case 69u: { G_ROOB(8u); uint2 r = g_fetch_u2(b.at, w); return uint4(r.x & 65535u, want > 1u ? (r.x >> 16) : 0u, want > 2u ? (r.y & 65535u) : 0u, want > 3u ? (r.y >> 16) : 0u); }
    case 70u: { G_ROOB(8u); uint2 r = g_fetch_u2(b.at, w); return uint4(uint(int(r.x << 16) >> 16), want > 1u ? uint(int(r.x) >> 16) : 0u, want > 2u ? uint(int(r.y << 16) >> 16) : 0u, want > 3u ? uint(int(r.y) >> 16) : 0u); }
    case 71u: { G_ROOB(8u); uint4 v = as_type<uint4>(float4(as_type<half4>(g_fetch_u2(b.at, w)))); return uint4(v.x, want > 1u ? v.y : 0u, want > 2u ? v.z : 0u, want > 3u ? v.w : 0u); }
    case 72u: case 73u: case 74u: case 75u: case 76u: case 77u: {
      G_ROOB(format >= 75u ? 16u : 12u);
#ifdef CODE
      if (__builtin_expect((b.at >> 40 & 0xfful) == 0xc5ul, 0))
        return uint4(g_word(b.at, w), want > 1u ? g_word(b.at + 4ul, w) : 0u, want > 2u ? g_word(b.at + 8ul, w) : 0u, want > 3u ? (format >= 75u ? g_word(b.at + 12ul, w) : (format < 74u ? 1u : 0x3f800000u)) : 0u);
#endif
      const device uint *p = (const device uint *)g_host(b.at & ~3ul, w);
      return uint4(p[0], want > 1u ? p[1] : 0u, want > 2u ? p[2] : 0u, want > 3u ? (format >= 75u ? p[3] : (format < 74u ? 1u : 0x3f800000u)) : 0u);
    }
    default: break;
    }
  }
  return g_fetchD_slow(format, sel, b, want, w);
}
__attribute__((noinline, pure)) static uint g_fetchD1_bd_slow(uint4 d, uint i, uint o, uint s, uint l, constant gpuEnv &w) {
  return g_fetchD(d.w >> 12 & 0x7fu, d.w & 0xfffu, g_buf_in(d, i, o, s, l), 1u, w).x;
}
__attribute__((noinline, pure)) static uint4 g_fetchD_bd_slow(uint4 d, uint i, uint o, uint s, uint l, uint want, constant gpuEnv &w) {
  return g_fetchD(d.w >> 12 & 0x7fu, d.w & 0xfffu, g_buf_in(d, i, o, s, l), want, w);
}
FMT_ATTR uint g_fetchD1_bd(thread const BufDesc &bd, uint i, uint o, uint s, uint l, constant gpuEnv &w) {
  uint raw_dw = (bd.flags >> 4) & 7u;
  if (__builtin_expect((bd.flags & 3u) == 0u && raw_dw != 0u, 1)) {
    uint oob = (bd.flags >> 2) & 3u;
    uint room = g_lin_room(bd.d.z, bd.stride, oob, i, o, s);
    if (__builtin_expect((oob == 0u && room != 0u) || 4u * raw_dw <= room, 1)) {
      ulong rel = ulong(s) + ulong(i) * bd.stride + o;
      if (__builtin_expect(rel < ulong(bd.limit), 1))
        return ((const device uint *)(bd.host & ~3ul))[(uint(rel) + (uint(bd.host) & 3u)) >> 2];
    } else return 0u;
  }
  return g_fetchD1_bd_slow(bd.d, i, o, s, l, w);
}
FMT_ATTR uint4 g_fetchD_bd(thread const BufDesc &bd, uint i, uint o, uint s, uint l, uint want, constant gpuEnv &w) {
  uint raw_dw = (bd.flags >> 4) & 7u;
  if (__builtin_expect((bd.flags & 3u) == 0u && want <= raw_dw, 1)) {
    uint oob = (bd.flags >> 2) & 3u;
    uint room = g_lin_room(bd.d.z, bd.stride, oob, i, o, s);
    if (__builtin_expect((oob == 0u && room != 0u) || 4u * raw_dw <= room, 1)) {
      ulong rel = ulong(s) + ulong(i) * bd.stride + o;
      if (__builtin_expect(rel < ulong(bd.limit), 1)) {
        const device uint *p = ((const device uint *)(bd.host & ~3ul)) + ((uint(rel) + (uint(bd.host) & 3u)) >> 2);
        return uint4(p[0], want > 1u ? p[1] : 0u, want > 2u ? p[2] : 0u, want > 3u ? p[3] : 0u);
      }
    } else return uint4(0u);
  }
  return g_fetchD_bd_slow(bd.d, i, o, s, l, want, w);
}
FMT_ATTR uint g_fetchD1_u4(uint4 d, uint index, uint offset, uint soffset, uint lane, constant gpuEnv &w) {
  Buf b = g_buf_in(d, index, offset, soffset, lane);
  uint fmt = d.w >> 12 & 0x7fu, sel = d.w & 0xfffu;
  uint raw_bytes = (fmt >= 20u && fmt <= 22u) ? 4u : (fmt >= 62u && fmt <= 64u) ? 8u
                 : (fmt >= 72u && fmt <= 74u) ? 12u : (fmt >= 75u && fmt <= 77u) ? 16u : 0u;
  if (__builtin_expect(b.step == 4u && (sel & 7u) == 4u && raw_bytes != 0u, 1)) {
    if (__builtin_expect(b.first || raw_bytes <= b.room, 1)) return g_word(b.at, w);
    return 0u;
  }
  return g_fetchD(fmt, sel, b, 1u, w).x;
}
FMT_WATTR void g_putD(uint format, uint sel, uint4 v, Buf b, constant gpuEnv &w) {
  if (__builtin_expect(b.step == 4u && sel == 0xfacu, 1)) {
    switch (format) {
    case 13u: { G_WOOB(2u); ulong pa = g_host_put(b.at & ~1ul, w); if (pa) *(device ushort *)pa = as_type<ushort>(half(as_type<float>(v.x))); return; }
    case 20u: case 21u: case 22u: G_W4(v.x);
    case 23u: { float2 f = as_type<float2>(v.xy); G_W4(pack_float_to_unorm2x16(select(float2(0.0f), f, f == f))); }
    case 24u: { float2 f = as_type<float2>(v.xy); G_W4(pack_float_to_snorm2x16(select(float2(0.0f), f, f == f))); }
    case 29u: G_W4(as_type<uint>(half2(as_type<float2>(v.xy))));
    case 56u: { float4 f = as_type<float4>(v); G_W4(pack_float_to_unorm4x8(select(float4(0.0f), f, f == f))); }
    case 57u: { float4 f = as_type<float4>(v); G_W4(pack_float_to_snorm4x8(select(float4(0.0f), f, f == f))); }
    case 60u: { uint4 c = min(v, uint4(255u)); G_W4(c.x | (c.y << 8) | (c.z << 16) | (c.w << 24)); }
    case 62u: case 63u: case 64u: G_W8(v.x, v.y);
    case 65u: { float4 f = as_type<float4>(v); f = select(float4(0.0f), f, f == f); G_W8(pack_float_to_unorm2x16(f.xy), pack_float_to_unorm2x16(f.zw)); }
    case 66u: { float4 f = as_type<float4>(v); f = select(float4(0.0f), f, f == f); G_W8(pack_float_to_snorm2x16(f.xy), pack_float_to_snorm2x16(f.zw)); }
    case 69u: { uint4 c = min(v, uint4(65535u)); G_W8(c.x | (c.y << 16), c.z | (c.w << 16)); }
    case 70u: { int4 c = clamp(as_type<int4>(v), int4(-32768), int4(32767)); G_W8((uint(c.x) & 65535u) | (uint(c.y) << 16), (uint(c.z) & 65535u) | (uint(c.w) << 16)); }
    case 71u: { float4 f = as_type<float4>(v); G_W8(as_type<uint>(half2(f.xy)), as_type<uint>(half2(f.zw))); }
    case 72u: case 73u: case 74u: { G_WOOB(12u); if (__builtin_expect(g_in_aperture(b.at + 8ul), 1)) { ulong pa = g_host_put(b.at & ~3ul, w); if (pa) { device uint *d = (device uint *)pa; d[0] = v.x; d[1] = v.y; d[2] = v.z; } return; } break; }
    case 75u: case 76u: case 77u: { G_WOOB(16u); if (__builtin_expect(g_in_aperture(b.at + 12ul), 1)) { ulong pa = g_host_put(b.at & ~3ul, w); if (pa) { device uint *d = (device uint *)pa; d[0] = v.x; d[1] = v.y; d[2] = v.z; d[3] = v.w; } return; } break; }
    default: break;
    }
  }
  g_putD_slow(format, sel, v, b, w);
}
#undef G_ROOB
#undef G_WOOB
#undef G_W4
#undef G_W8
inline uint2 g_fetchD16_4(uint format, uint sel, Buf b, constant gpuEnv &w) {
  if (__builtin_expect(sel == 0xfacu && b.step == 4u, 1)) {
#ifdef XN_FAST_MATH
    if (format == 71u || format == 69u || format == 70u) {
#else
    if (format == 69u || format == 70u) {
#endif
      if (__builtin_expect(!(b.first || 8u <= b.room), 0)) return uint2(0u);
      return g_fetch_u2(b.at, w);
    }
  }
  uint4 r = g_fetchD(format, sel, b, 4u, w);
  if (__builtin_expect(g_fmt_cls(format) == 0u, 1)) return as_type<uint2>(half4(as_type<float4>(r)));
  return uint2((r.x & 0xffffu) | ((r.y & 0xffffu) << 16), (r.z & 0xffffu) | ((r.w & 0xffffu) << 16));
}
inline uint g_fetchD16_2(uint format, uint sel, Buf b, constant gpuEnv &w) {
  if (__builtin_expect((sel & 0x3fu) == 0x2cu && b.step == 4u, 1)) {
#ifdef XN_FAST_MATH
    if (format == 29u || format == 27u || format == 28u) {
#else
    if (format == 27u || format == 28u) {
#endif
      if (__builtin_expect(!(b.first || 4u <= b.room), 0)) return 0u;
      return g_word(b.at, w);
    }
  }
  uint4 r = g_fetchD(format, sel, b, 2u, w);
  if (__builtin_expect(g_fmt_cls(format) == 0u, 1)) return as_type<uint>(half2(as_type<float2>(r.xy)));
  return (r.x & 0xffffu) | ((r.y & 0xffffu) << 16);
}
inline void g_putD16_4(uint format, uint sel, uint2 v, Buf b, constant gpuEnv &w) {
  if (__builtin_expect(sel == 0xfacu && b.step == 4u, 1)) {
#ifdef XN_FAST_MATH
    if (format == 71u || format == 69u || format == 70u) {
#else
    if (format == 69u || format == 70u) {
#endif
      if (__builtin_expect(!(b.first || 8u <= b.room), 0)) return;
      if (__builtin_expect(g_in_aperture(b.at + 4ul), 1)) {
        ulong p = g_host_put(b.at & ~3ul, w);
        if (p) { device uint *d = (device uint *)p; d[0] = v.x; d[1] = v.y; }
        return;
      }
      ulong p0 = g_host_put(b.at & ~3ul, w); if (p0) *(device uint *)p0 = v.x;
      ulong p1 = g_host_put((b.at + 4ul) & ~3ul, w); if (p1) *(device uint *)p1 = v.y;
      return;
    }
  }
  uint c = g_fmt_cls(format);
  uint4 u = __builtin_expect(c == 0u, 1) ? as_type<uint4>(float4(as_type<half4>(v)))
          : c == 1u ? uint4(v.x & 0xffffu, v.x >> 16, v.y & 0xffffu, v.y >> 16)
                    : uint4(uint(int(v.x << 16) >> 16), uint(int(v.x) >> 16), uint(int(v.y << 16) >> 16), uint(int(v.y) >> 16));
  g_putD(format, sel, u, b, w);
}
inline void g_putD16_2(uint format, uint sel, uint v, Buf b, constant gpuEnv &w) {
  if (__builtin_expect((sel & 0x3fu) == 0x2cu && b.step == 4u, 1)) {
#ifdef XN_FAST_MATH
    if (format == 29u || format == 27u || format == 28u) {
#else
    if (format == 27u || format == 28u) {
#endif
      if (__builtin_expect(!(b.first || 4u <= b.room), 0)) return;
      ulong p = g_host_put(b.at & ~3ul, w); if (p) *(device uint *)p = v;
      return;
    }
  }
  uint c = g_fmt_cls(format);
  uint2 u = __builtin_expect(c == 0u, 1) ? as_type<uint2>(float2(as_type<half2>(v)))
          : c == 1u ? uint2(v & 0xffffu, v >> 16)
                    : uint2(uint(int(v << 16) >> 16), uint(int(v) >> 16));
  g_putD(format, sel, uint4(u, 0u, 0u), b, w);
}
