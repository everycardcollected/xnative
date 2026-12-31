// exec_p2_fuse_core.h: fg_guard_comp per pixel, the fused present2 FG pass (fg_guard + comp2d for the interpolated frame idst). One
// source for MSL and C++, like exec_fg_guard_core.h: no preprocessor lines, no string or character literals inside XN_FG_CORE(...).
// tests/unit/test_p2_fuse_math.cpp compiles it as C++.
// The unfused path is fg_guard (writes 'guarded', BGRA8Unorm or RGBA16Float), a Dispatch -> Dispatch barrier, then comp2d (has0 = 1,
// srgb0 = 0, same-size read of 'guarded', UI plane t1 composited on top). p2_store_load reproduces the intermediate's texture write +
// read in registers:
// quant 0 / 2: 8-bit unorm. MSL write rule: NaN -> 0, clamp to [0, 1], round to nearest even of f * 255. quant 0 rounds the float product
// f * 255 (the rule as written); quant 2 rounds the exact product (in case the store unit converts with a wider intermediate; only ties
// of the float product can differ). Read back is the correctly rounded c / 255 (Markstein: r = RN(1 / 255), one fma correction step).
// quant 1: RGBA16Float. Write rounds to nearest even half, read widens exactly.
// p2_ui_over is comp2d's has1 tail statement for statement (comp_lin_to_srgb, fma(c, 1 - ui.a, ui.rgb)).
#ifndef XN_FG_CORE
#error "include exec_p2_fuse_core.h through exec_fg.inc (MSL) or the CPU shim"
#endif
XN_FG_CORE(
struct FgCompArgs { FgGuardArgs ga; uint has1; uint srgb1; uint dw; uint dh; uint quant; uint pad0; uint pad1; uint pad2; };

inline float p2_unorm8_load(float k) {
  constexpr float r = 1.0f / 255.0f;
  float q0 = k * r;
  float res = fma(-q0, 255.0f, k);
  return fma(res, r, q0);
}
inline float p2_unorm8_code(float f, uint quant) {
  float s = (f > 0.0f) ? min(f, 1.0f) : 0.0f;  /* NaN, -0 and negatives -> +0 (a unorm code reads back as +0) */
  float p = s * 255.0f;
  float k = rint(p);
  if (quant == 2u) {
    float lo = floor(p);
    if (p - lo == 0.5f) {
      float e = fma(s, 255.0f, -p);
      if (e > 0.0f) k = lo + 1.0f;
      else if (e < 0.0f) k = lo;
    }
  }
  return k;
}
inline float p2_half_rt(float f) { return float(half(f)); }
inline float3 p2_store_load(float3 v, uint quant) {
  if (quant == 1u) return float3(p2_half_rt(v.x), p2_half_rt(v.y), p2_half_rt(v.z));
  return float3(p2_unorm8_load(p2_unorm8_code(v.x, quant)), p2_unorm8_load(p2_unorm8_code(v.y, quant)),
                p2_unorm8_load(p2_unorm8_code(v.z, quant)));
}

inline float3 p2_lin_to_srgb(float3 x) {
  x = saturate(x);
  float3 lo = x * 12.92f;
  float3 hi = 1.055f * pow(max(x, float3(1e-7f)), float3(1.0f / 2.4f)) - 0.055f;
  return select(hi, lo, x <= 0.0031308f);
}
inline float3 p2_ui_over(float3 c, float4 ui, uint srgb1) {
  float3 u = float3(ui.x, ui.y, ui.z);
  if (srgb1 != 0u) u = p2_lin_to_srgb(u);
  return fma(c, float3(1.0f - ui.w), u);
}
)
