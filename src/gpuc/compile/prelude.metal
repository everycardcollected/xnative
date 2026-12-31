// What the instructions mean where Metal has no operation that means the same.
#ifndef G_UNIF
#define G_UNIF(x) (x)
#endif
#ifndef G_UNIF64
#define G_UNIF64(x) (x)
#endif
inline uint g_bfeu(uint a, uint o, uint w) { return extract_bits(a, o, min(w, 32u - o)); }
inline int g_bfei(int a, uint o, uint w) { return extract_bits(a, o, min(w, 32u - o)); }
inline uint g_vbfeu(uint a, uint o, uint w) { return extract_bits(a, o, min(w, 32u - o)); }
inline int g_vbfei(int a, uint o, uint w) { return extract_bits(a, o, min(w, 32u - o)); }
inline uint g_ffbhi(int a) { uint x = uint(a < 0 ? ~a : a); return x ? clz(x) : ~0u; }
inline uint g_ffbhi(uint a) { return g_ffbhi(int(a)); }
inline ulong g_spread(uint a) { ulong x = a; x = (x | x << 16) & 0x0000ffff0000fffful; x = (x | x << 8) & 0x00ff00ff00ff00fful; x = (x | x << 4) & 0x0f0f0f0f0f0f0f0ful; x = (x | x << 2) & 0x3333333333333333ul; return (x | x << 1) & 0x5555555555555555ul; }
inline uint g_wqm(uint x) { x = (x | x >> 1 | x >> 2 | x >> 3) & 0x11111111u; return x * 15u; }
inline ulong g_wqm(ulong x) { return as_type<ulong>(uint2(g_wqm(uint(x)), g_wqm(uint(x >> 32)))); }
#ifndef XN_VERTEX_STAGE
inline bool g_quad_any(bool b) { uint q = uint(b); q |= simd_shuffle_xor(q, 1); q |= simd_shuffle_xor(q, 2); return q != 0u; }
#endif
inline uint g_first(uint a, uint b) { return a ? ctz(a) : b ? 32u + ctz(b) : 0u; }
__attribute__((noinline, pure)) ulong g_add_f64(ulong a, ulong b) {
  constexpr ulong SIGN = 0x8000000000000000ul, EXP_M = 0x7ff0000000000000ul, FRAC_M = 0x000ffffffffffffful, QNAN = 0x7ff8000000000000ul;
  ulong sa = a >> 63, sb = b >> 63;
  uint ea = uint((a >> 52) & 0x7fful), eb = uint((b >> 52) & 0x7fful);
  ulong fa = a & FRAC_M, fb = b & FRAC_M;
  if (ea == 0x7ffu || eb == 0x7ffu) {
    if ((ea == 0x7ffu && fa != 0ul) || (eb == 0x7ffu && fb != 0ul)) return QNAN;
    if (ea == 0x7ffu && eb == 0x7ffu) return sa == sb ? a : QNAN;
    return ea == 0x7ffu ? a : b;
  }
  if ((a & ~SIGN) == 0ul) return (b & ~SIGN) == 0ul ? (a & b) : b;
  if ((b & ~SIGN) == 0ul) return a;
  ulong ma = (ea ? (fa | (1ul << 52)) : fa) << 3;
  ulong mb = (eb ? (fb | (1ul << 52)) : fb) << 3;
  int eia = ea ? int(ea) : 1, eib = eb ? int(eb) : 1;
  if (eia < eib || (eia == eib && ma < mb)) {
    ulong ts = sa; sa = sb; sb = ts;
    int te = eia; eia = eib; eib = te;
    ulong tm = ma; ma = mb; mb = tm;
  }
  int diff = eia - eib;
  if (diff >= 57) mb = mb != 0ul ? 1ul : 0ul;
  else if (diff > 0) mb = (mb >> diff) | ulong((mb << (64 - diff)) != 0ul);
  ulong m; int e = eia;
  if (sa == sb) {
    m = ma + mb;
    if (m >= (1ul << 56)) { m = (m >> 1) | (m & 1ul); e++; }
  } else {
    m = ma - mb;
    if (m == 0ul) return 0ul;
    int sh = int(clz(m)) - 8;
    if (sh > 0) {
      if (e - sh >= 1) { m <<= sh; e -= sh; }
      else { m <<= (e - 1); e = 1; }
    }
  }
  ulong rem = m & 7ul; m >>= 3;
  if (rem > 4ul || (rem == 4ul && (m & 1ul))) {
    m++;
    if (m == (1ul << 53)) { m >>= 1; e++; }
  }
  if (e >= 0x7ff) return (sa << 63) | EXP_M;
  if (e == 1 && m < (1ul << 52)) return (sa << 63) | m;
  return (sa << 63) | (ulong(e) << 52) | (m & FRAC_M);
}
__attribute__((noinline, pure)) float g_f64_to_f32(ulong u, bool keep) {
  uint s = uint(u >> 63) << 31;
  int e64 = int((u >> 52) & 0x7fful);
  ulong f64 = u & 0x000ffffffffffffful;
  if (e64 == 0x7ff) return as_type<float>(s | 0x7f800000u | (f64 ? 0x00400000u : 0u));
  if (e64 == 0) return as_type<float>(s);
  int e32 = e64 - 896;
  if (e32 >= 255) return as_type<float>(s | 0x7f800000u);
  if (e32 > 0) {
    uint m32 = uint(f64 >> 29);
    ulong rem = f64 & ((1ul << 29) - 1ul), half_ = 1ul << 28;
    if (rem > half_ || (rem == half_ && (m32 & 1u))) {
      m32++;
      if (m32 == 0x00800000u) { m32 = 0u; e32++; if (e32 >= 255) return as_type<float>(s | 0x7f800000u); }
    }
    return as_type<float>(s | (uint(e32) << 23) | m32);
  }
  int shift = 1 - e32;
  if (shift > 25) return as_type<float>(s);
  ulong sig = f64 | (1ul << 52);
  int sh = 29 + shift;
  uint m32 = uint(sig >> sh);
  ulong rem = sig & ((1ul << sh) - 1ul), half_ = 1ul << (sh - 1);
  if (rem > half_ || (rem == half_ && (m32 & 1u))) m32++;
  if (m32 >= 0x00800000u) return as_type<float>(s | 0x00800000u);
  return as_type<float>(s | (keep ? m32 : 0u));
}
inline uint g_perm1(uint a, uint b, uint s) {
  ulong x = as_type<ulong>(uint2(b, a));
  return s > 12u ? 255u : s == 12u ? 0u : s >= 8u ? ((s & 2u ? a : b) >> (s & 1u ? 31u : 15u) & 1u) * 255u : uint(x >> (8u * (s & 7u))) & 255u;
}
inline uint g_perm(uint a, uint b, uint c) {
  if ((c & 0xf8f8f8f8u) == 0u) {
    ulong x = as_type<ulong>(uint2(b, a));
    return (uint(x >> (8u * (c & 7u))) & 255u) |
           ((uint(x >> (8u * (c >> 8 & 7u))) & 255u) << 8) |
           ((uint(x >> (8u * (c >> 16 & 7u))) & 255u) << 16) |
           ((uint(x >> (8u * (c >> 24 & 7u))) & 255u) << 24);
  }
  return g_perm1(a, b, c & 255u) | g_perm1(a, b, c >> 8 & 255u) << 8 | g_perm1(a, b, c >> 16 & 255u) << 16 | g_perm1(a, b, c >> 24) << 24;
}
inline float g_sat(float a);
inline bool g_isnan(float a) { return (as_type<uint>(a) & 0x7fffffffu) > 0x7f800000u; }
inline bool g_isnan(half a) { return (as_type<ushort>(a) & 0x7fffu) > 0x7c00u; }
inline bool g_un(float a, float b) { return g_isnan(a) || g_isnan(b); }
inline bool g_un(half a, half b) { return g_isnan(a) || g_isnan(b); }
inline bool g_lg(float a, float b) { return a < b || a > b; }
inline bool g_lg(half a, half b) { return a < b || a > b; }
inline bool g_class(uint x, uint m) {
  uint e = x >> 23 & 255u, f = x & 0x7fffffu, s = x >> 31;
  uint k = e == 255u ? (f ? (f >> 22 ? 1u : 0u) : s ? 2u : 9u) : e ? (s ? 3u : 8u) : f ? (s ? 4u : 7u) : s ? 5u : 6u;
  return (bool)(m >> k & 1u);
}
// -0 is below +0; of a NaN and a number, the number
#ifdef XN_FAST_MATH
inline float g_flush(float a) { return a; }
inline float g_addKeep(float a, float b) { return a + b; }
inline float g_neg32(float a) { return -a; }
inline float g_mul(float a, float b) { return a * b; }
inline float g_fma(float a, float b, float c) { return fma(a, b, c); }
inline float g_min(float a, float b) { return fmin(a, b); }
inline float g_max(float a, float b) { return fmax(a, b); }
inline half g_min(half a, half b) { return fmin(a, b); }
inline half g_max(half a, half b) { return fmax(a, b); }
inline half2 g_min(half2 a, half2 b) { return fmin(a, b); }
inline half2 g_max(half2 a, half2 b) { return fmax(a, b); }
inline float g_min3(float a, float b, float c) { return min3(a, b, c); }
inline float g_max3(float a, float b, float c) { return max3(a, b, c); }
inline half g_min3(half a, half b, half c) { return min3(a, b, c); }
inline half g_max3(half a, half b, half c) { return max3(a, b, c); }
#else
inline float g_flush(float a) { uint u = as_type<uint>(a); return u & 0x7f800000u ? a : as_type<float>(u & 0x80000000u); } // fmin and fmax do not flush [M]
// A finite term is an integer significand times a power of two. Align at bit 62;
// the product occupies at most 48 bits, leaving room for a rounding sticky bit.
inline ulong g_sig(uint u) { return (u & 0x7fffffu) | ((u & 0x7f800000u) ? 0x800000u : 0u); }
inline int g_exp(uint u) { return int(max(1u, (u >> 23) & 255u)) - 150; }
inline ulong g_shiftJam(ulong x, int n) {
  if (n >= 64) return x != 0ul;
  return n == 0 ? x : (x >> n) | ulong((x << (64 - n)) != 0ul);
}
__attribute__((noinline)) float g_fp32(ulong a, int ea, uint sa, ulong b, int eb, uint sb, bool keep) {
  if (a == 0ul && b == 0ul) return as_type<float>(sa & sb);
  if (a) { int n = int(clz(a)) - 1; a <<= n; ea -= n; }
  if (b) { int n = int(clz(b)) - 1; b <<= n; eb -= n; }
  if (!a || (b && (ea < eb || (ea == eb && a < b)))) {
    ulong t = a; a = b; b = t;
    int e = ea; ea = eb; eb = e;
    uint s = sa; sa = sb; sb = s;
  }
  if (b) b = g_shiftJam(b, ea - eb);
  ulong x = sa == sb ? a + b : a - b;
  if (!x) return 0.0f;
  int top = 63 - int(clz(x)), e = ea + top;
  int n = max(top - 23, -149 - ea);
  uint r = 0u;
  if (n <= 0) r = uint(x << -n);
  else if (n < 64) {
    ulong half_ = 1ul << (n - 1), tail = x & ((half_ << 1) - 1ul);
    r = uint(x >> n);
    r += tail > half_ || (tail == half_ && (r & 1u));
  } else if (n == 64) r = x > (1ul << 63);
  uint bits = (uint(max(-127, e) + 127) << 23) + r - (e >= -126 ? 0x800000u : 0u);
  if (e > 127 || bits >= 0x7f800000u) bits = 0x7f800000u;
  return as_type<float>(sa | (keep || bits >= 0x800000u ? bits : 0u));
}
inline float g_addKeep(float a, float b) {
  uint u = as_type<uint>(a), v = as_type<uint>(b);
  if ((u & 0x7f800000u) == 0x7f800000u || (v & 0x7f800000u) == 0x7f800000u) return a + b;
  return g_fp32(g_sig(u), g_exp(u), u & 0x80000000u, g_sig(v), g_exp(v), v & 0x80000000u, true);
}
inline float g_neg32(float a) { return as_type<float>(as_type<uint>(a) ^ 0x80000000u); }
inline float g_mul(float a, float b) {
  a = g_flush(a), b = g_flush(b);
  float r = a * b;
  uint u = as_type<uint>(a), v = as_type<uint>(b), sign = (u ^ v) & 0x80000000u;
  if ((as_type<uint>(r) & 0x7fffffffu) || !(u & 0x7fffffffu) || !(v & 0x7fffffffu)) return r;
  return g_fp32(g_sig(u) * g_sig(v), g_exp(u) + g_exp(v), sign, 0ul, 0, sign, false);
}
inline float g_fma(float a, float b, float c) {
  a = g_flush(a), b = g_flush(b), c = g_flush(c);
  float r = fma(a, b, c);
  if (as_type<uint>(r) & 0x7fffffffu) return r;
  uint u = as_type<uint>(a), v = as_type<uint>(b), w = as_type<uint>(c);
  return g_fp32(g_sig(u) * g_sig(v), g_exp(u) + g_exp(v), (u ^ v) & 0x80000000u,
                g_sig(w), g_exp(w), w & 0x80000000u, false);
}
inline float g_min(float a, float b) { float r = fmin(a, b); uint x = as_type<uint>(a), y = as_type<uint>(b); return a == b ? g_flush(as_type<float>(as_type<uint>(r) | ((x | y) & 0x80000000u))) : g_flush(r); }
inline float g_max(float a, float b) { float r = fmax(a, b); uint x = as_type<uint>(a), y = as_type<uint>(b); return a == b ? g_flush(as_type<float>((as_type<uint>(r) & 0x7fffffffu) | (x & y & 0x80000000u))) : g_flush(r); }
inline half g_min(half a, half b) { half r = fmin(a, b); ushort x = as_type<ushort>(a), y = as_type<ushort>(b); return a == b ? as_type<half>(ushort(as_type<ushort>(r) | ((x | y) & 0x8000))) : r; }
inline half g_max(half a, half b) { half r = fmax(a, b); ushort x = as_type<ushort>(a), y = as_type<ushort>(b); return a == b ? as_type<half>(ushort((as_type<ushort>(r) & 0x7fff) | (x & y & 0x8000))) : r; }
inline half2 g_min(half2 a, half2 b) { return half2(g_min(a.x, b.x), g_min(a.y, b.y)); }
inline half2 g_max(half2 a, half2 b) { return half2(g_max(a.x, b.x), g_max(a.y, b.y)); }
inline float g_min3(float a, float b, float c) { return g_min(g_min(a, b), c); }
inline float g_max3(float a, float b, float c) { return g_max(g_max(a, b), c); }
inline half g_min3(half a, half b, half c) { return g_min(g_min(a, b), c); }
inline half g_max3(half a, half b, half c) { return g_max(g_max(a, b), c); }
#endif
#ifdef XN_FAST_MATH
template <typename T> __attribute__((always_inline)) inline T g_med3(T a, T b, T c) { return median3(a, b, c); }
#else
template <typename T> __attribute__((always_inline)) inline T g_med3(T a, T b, T c) {
  if (g_isnan(a) || g_isnan(b) || g_isnan(c)) return g_min(g_min(a, b), c);
  T m = g_max(g_max(a, b), c);
  return m == a ? g_max(b, c) : m == b ? g_max(a, c) : g_max(a, b);
}
#endif
#ifdef XN_FAST_MATH
inline float g_sat(float a) { return saturate(a); }
inline half g_sat(half a) { return saturate(a); }
inline half2 g_sat(half2 a) { return saturate(a); }
inline float g_omod(float a, float k) { return a * k; }
#else
inline float g_sat(float a) { return a >= 1.0f ? 1.0f : a > 0.0f ? a : 0.0f; } // a denormal is not above 0
inline half g_sat(half a) { return a >= 1.0h ? 1.0h : a > 0.0h ? a : 0.0h; }
inline half2 g_sat(half2 a) { return half2(g_sat(a.x), g_sat(a.y)); }
inline float g_omod(float a, float k) { return a * k + 0.0f; }
#endif
#ifdef XN_FAST_MATH
inline float g_mulleg(float a, float b) { return a == 0.0f || b == 0.0f ? 0.0f : a * b; }
inline float g_mulleg_f1(float a, float b) { return a == 0.0f ? 0.0f : a * b; }
inline float g_madleg_f1(float a, float b, float c) { return g_mulleg_f1(a, b) + c; }
#else
inline float g_mulleg(float a, float b) { return a == 0.0f || b == 0.0f ? 0.0f : g_mul(a, b); }
inline float g_mulleg_f1(float a, float b) { return a == 0.0f ? 0.0f : g_mul(a, b); }
inline float g_madleg_f1(float a, float b, float c) { return g_mulleg_f1(a, b) + c; }
#endif
inline float g_mad(float a, float b, float c) { return g_mul(a, b) + c; }
inline float g_madleg(float a, float b, float c) { float p = g_mulleg(a, b); return p + c; }
inline float g_fract(float a) { float r = a - floor(a); return r >= 1.0f ? 0x1.fffffep-1f : r; }
inline half g_fract(half a) { half r = a - floor(a); return r >= 1.0h ? 0.99951171875h : r; }
inline half g_neg(half a) { return as_type<half>(ushort(as_type<ushort>(a) ^ 0x8000)); }
inline uint g_unorm16(float a) { return uint(rint(g_sat(a) * 65535.0f)); }
inline uint g_snorm16(float a) { return uint(int(rint((g_isnan(a) ? 0.0f : clamp(a, -1.0f, 1.0f)) * 32767.0f))) & 0xffffu; }
inline int g_mul24(int a, int b) { return int(uint(int(uint(a) << 8) >> 8) * uint(int(uint(b) << 8) >> 8)); }
inline uint g_f2u(float a) { return a >= 4294967296.0f ? ~0u : a > 0.0f ? uint(a) : 0u; }
inline int g_f2i(float a) { return a >= 2147483648.0f ? int(0x7fffffff) : a < -2147483648.0f ? int(0x80000000u) : !g_isnan(a) ? int(a) : 0; }
// f32 to f16 toward zero (always exact, even under XN_FAST_MATH)
inline half g_rtz(float a) {
  uint u = as_type<uint>(a), m = u & 0x7fffffffu, s = u >> 16 & 0x8000u, r;
  if (m > 0x7f800000u) r = 0x7e00u;
  else if (m == 0x7f800000u) r = 0x7c00u;
  else if (m >= 0x477fe000u) r = 0x7bffu;
  else if (m >= 0x38800000u) r = (m - 0x38000000u) >> 13;
  else if (m >= 0x33800000u) r = ((m & 0x7fffffu) | 0x800000u) >> (126u - (m >> 23));
  else r = 0u;
  return as_type<half>(ushort(s | r));
}
#ifdef XN_FAST_MATH
inline half g_addz(half a, half b) { return a + b; }
inline half g_mulz(half a, half b) { return a * b; }
inline half g_fmaz(half a, half b, half c) { return fma(a, b, c); }
inline half2 g_addz(half2 a, half2 b) { return a + b; }
inline half2 g_mulz(half2 a, half2 b) { return a * b; }
inline half2 g_fmaz(half2 a, half2 b, half2 c) { return fma(a, b, c); }
#else
// sums and products of f16 toward zero: in f32 to odd, then cut
inline float g_odd(float s, float e) { // e: what s lacks
  uint u = as_type<uint>(s);
  if (e != 0.0f && !(u & 1u) && !isinf(s)) u = (e > 0.0f) == (s > 0.0f) ? u + 1u : u - 1u;
  return as_type<float>(u);
}
inline float g_sumOdd(float a, float b) { float s = a + b, t = s - a, e = (a - (s - t)) + (b - t); return isinf(s) || s != s || s == 0.0f ? s : g_odd(s, e); }
inline half g_addz(half a, half b) { return g_rtz(g_sumOdd(float(a), float(b))); }
inline half g_mulz(half a, half b) { return g_rtz(float(a) * float(b)); }
inline half g_fmaz(half a, half b, half c) { return g_rtz(g_sumOdd(float(a) * float(b), float(c))); }
inline half2 g_addz(half2 a, half2 b) { return half2(g_addz(a.x, b.x), g_addz(a.y, b.y)); }
inline half2 g_mulz(half2 a, half2 b) { return half2(g_mulz(a.x, b.x), g_mulz(a.y, b.y)); }
inline half2 g_fmaz(half2 a, half2 b, half2 c) { return half2(g_fmaz(a.x, b.x, c.x), g_fmaz(a.y, b.y, c.y)); }
#endif
inline float g_ldexp(float a, int n) {
  uint u = as_type<uint>(a), e = u >> 23 & 255u;
  int k = int(e) + clamp(n, -600, 600);
  return e == 255u ? a : e == 0u ? as_type<float>(u & 0x80000000u) : k >= 255 ? as_type<float>((u & 0x80000000u) | 0x7f800000u) : k <= 0 ? as_type<float>(u & 0x80000000u) : as_type<float>((u & 0x807fffffu) | uint(k) << 23);
}
inline float g_frexp(float a) {
  uint u = as_type<uint>(a), e = u & 0x7f800000u;
  return e == 0x7f800000u ? a : as_type<float>(e == 0u ? u & 0x80000000u : (u & 0x807fffffu) | 0x3f000000u);
}
inline float g_cubeid(float x, float y, float z) { return fabs(z) >= fabs(x) && fabs(z) >= fabs(y) ? (z < 0.0f ? 5.0f : 4.0f) : fabs(y) >= fabs(x) ? (y < 0.0f ? 3.0f : 2.0f) : x < 0.0f ? 1.0f : 0.0f; }
inline float g_flip(float x) { return g_flush(as_type<float>(as_type<uint>(x) ^ 0x80000000u)); }
inline float g_cubesc(float x, float y, float z) { return fabs(z) >= fabs(x) && fabs(z) >= fabs(y) ? (z < 0.0f ? g_flip(x) : g_flush(x)) : fabs(y) >= fabs(x) ? g_flush(x) : x < 0.0f ? g_flush(z) : g_flip(z); }
inline float g_cubetc(float x, float y, float z) { return fabs(z) >= fabs(x) && fabs(z) >= fabs(y) ? g_flip(y) : fabs(y) >= fabs(x) ? (y < 0.0f ? g_flip(z) : g_flush(z)) : g_flip(y); }
inline float g_cubema(float x, float y, float z) { return 2.0f * (fabs(z) >= fabs(x) && fabs(z) >= fabs(y) ? z : fabs(y) >= fabs(x) ? y : x); }
struct gpuEnv { ulong user, window, views, samplers; uint nviews, nsamplers; ulong fault; uint addr_hi[2]; ulong scratch; uint dispatch[3], tag; uint group_base[3], pad1; };
