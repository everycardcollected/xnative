#include <metal_stdlib>
using namespace metal;
#ifdef XN_FAST_MATH
inline float gpu_rcp(float a) { return 1.0f / a; }
inline float gpu_sqrt(float a) { return sqrt(a); }
inline float gpu_rsqrt(float a) { return rsqrt(a); }
inline float gpu_exp2(float x) { return exp2(x); }
inline float gpu_log2(float x) { return log2(x); }
inline float gpu_sin(float x) { return sinpi(2.0f * (x - rint(x))); }
inline float gpu_cos(float x) { return cospi(2.0f * (x - rint(x))); }
inline half gpu_rcp16(half a) { return 1.0h / a; }
inline half gpu_sqrt16(half a) { return sqrt(a); }
inline half gpu_rsqrt16(half a) { return rsqrt(a); }
inline half gpu_exp216(half a) { return exp2(a); }
inline half gpu_log216(half a) { return log2(a); }
inline half gpu_sin16(half a) { return sinpi(2.0h * (a - rint(a))); }
inline half gpu_cos16(half a) { return cospi(2.0h * (a - rint(a))); }
#else
#pragma METAL fp contract(off)
// The approximate operations: one function of the input bits each. f32 denormals are zeros (this GPU flushes them).
inline float gpu_rcp(float a) { return 1.0f / a; }
inline float gpu_sqrt(float a) { return precise::sqrt(a); }
inline float gpu_rsqrt(float a) { return a == 0.0f ? as_type<float>((as_type<uint>(a) & 0x80000000u) | 0x7f800000u) : precise::rsqrt(a); }
inline float gpu_exp2(float x) {
  float n = rint(clamp(x, -200.0f, 200.0f)), f = x - n;
  float p = fma(fma(fma(fma(fma(fma(1.5252734e-5f, f, 1.5403530e-4f), f, 1.3333558e-3f), f, 9.6181291e-3f), f, 5.5504109e-2f), f, 2.4022651e-1f), f, 6.9314718e-1f);
  p = fma(p, f, 1.0f);
  int k = int(n);
  float r = k > 127 ? p * 2.0f * as_type<float>(uint(min(k, 128) + 126) << 23) : p * as_type<float>(uint(max(k, -126) + 127) << 23);
  return ((as_type<uint>(x) & 0x7fffffffu) > 0x7f800000u) ? x : x >= 128.0f ? INFINITY : x < -126.0f ? 0.0f : r;
}
inline float gpu_log2(float x) {
  uint u = as_type<uint>(x);
  int e = int(u + 0x004afb0du) >> 23; // the mantissa in [sqrt(1/2), sqrt(2))
  e -= 127;
  float m = as_type<float>(u - (uint(e) << 23)), f = m - 1.0f, s = f / (2.0f + f), z = s * s, w = z * z;
  float R = z * (6.6666662693e-01f + w * 2.8498786688e-01f) + w * (4.0000972152e-01f + w * 2.4279078841e-01f);
  float h = 0.5f * f * f, hi = as_type<float>(as_type<uint>(f - h) & 0xfffff000u), lo = (f - hi) - h + s * (h + R);
  float a = hi * 1.4428710938e+00f, b = (lo + hi) * -1.7605285393e-04f + lo * 1.4428710938e+00f, k = float(e), t = k + a;
  float r = t + ((k - t) + a + b);
  return ((u & 0x7fffffffu) > 0x7f800000u) || x < 0.0f ? NAN : x == 0.0f ? -INFINITY : u == 0x7f800000u ? x : r;
}
inline float g_turn(float x, bool isCos) { // sin or cos of 2 pi x
  float r = x - rint(x), q = rint(4.0f * r), t = fma(q, -0.25f, r), z = t * t;
  float s = fma(fma(fma(fma(3.9657974e+1f, z, -7.6705857e+1f), z, 8.1605247e+1f), z, -4.1341702e+1f), z, 6.2831853e+0f) * t;
  float c = fma(fma(fma(fma(5.8912460e+1f, z, -8.5450058e+1f), z, 6.4939394e+1f), z, -1.9739209e+1f), z, 1.0f);
  int k = (int(q) + (isCos ? 1 : 0)) & 3;
  float y = k & 1 ? c : s;
  return k & 2 ? -y : y;
}
inline float gpu_sin(float x) { float y = g_turn(x, false); return ((as_type<uint>(x) & 0x7fffffffu) >= 0x7f800000u) ? NAN : fabs(x) > 256.0f ? 0.0f : y == 0.0f ? as_type<float>(as_type<uint>(x) & 0x80000000u) : y; }
inline float gpu_cos(float x) { float y = g_turn(x, true); return ((as_type<uint>(x) & 0x7fffffffu) >= 0x7f800000u) ? NAN : fabs(x) > 256.0f ? 1.0f : y == 0.0f ? 0.0f : y; }
inline half gpu_rcp16(half a) { return half(gpu_rcp(float(a))); }
inline half gpu_sqrt16(half a) { return half(gpu_sqrt(float(a))); }
inline half gpu_rsqrt16(half a) { return half(gpu_rsqrt(float(a))); }
inline half gpu_exp216(half a) { return half(gpu_exp2(float(a))); }
inline half gpu_log216(half a) { return half(gpu_log2(float(a))); }
inline half gpu_sin16(half a) { return half(gpu_sin(float(a))); }
inline half gpu_cos16(half a) { return half(gpu_cos(float(a))); }
#endif
