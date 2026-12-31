// exec_fg_guard_core.h: fg_guard's per-pixel logic. One source, two compilers: exec_fg.inc stringizes it into the MSL library (XN_FG_CORE
// = #__VA_ARGS__) and tests/unit/test_fg_guard.cpp compiles it as C++ against tests/unit/fg_msl_shim.h (XN_FG_CORE = __VA_ARGS__). So
// everything executable lives inside XN_FG_CORE(...), without preprocessor lines and string or character literals.
// Colors are the real scene frames prev (t = 0) and curr (t = 1) and the interpolator output (t = 0.5), all at output resolution. Guide
// motion is FFX prev - cur in render pixels; mv_to_out converts it to output pixels (fgMvScale * out / in). Content at output position p
// at t = 0.5 sits at p + mv/2 in prev and p - mv/2 in curr.
// flags: the game always passes 0, the interpolator's picture with only broken values repaired. What the shader can do besides:
// - bit 1: 3x3 neighbourhood clamp, the interpolated value must be a colour one of the real frames has within one pixel.
// - bit 3: on top of it, keep values present in both real frames along this pixel's guide motion.
// Bits 0 and 2 are ignored.
#ifndef XN_FG_CORE
#error "include exec_fg_guard_core.h through exec_fg.inc (MSL) or tests/unit/fg_msl_shim.h (CPU)"
#endif
XN_FG_CORE(
struct FgGuardArgs { float2 mv_to_out; uint flags; uint pad; };

inline float3 fg_c3(float4 c) { return float3(c.x, c.y, c.z); }
inline float fg_luma(float3 c) { return dot(c, float3(0.2126f, 0.7152f, 0.0722f)); }
inline float fg_maxabs(float3 c) { float3 m = abs(c); return max(m.x, max(m.y, m.z)); }

// Clamped read. Out-of-range taps repeat the edge texel.
template<typename T> inline float3 fg_px(T t, int2 q) {
  int2 end = int2(int(t.get_width()) - 1, int(t.get_height()) - 1);
  return fg_c3(t.read(uint2(clamp(q, int2(0), end))));
}

// Guide motion (prev - cur, output pixels) at output position pos (pixel-centre coordinates). Invalid -> 0.
template<typename M> inline float2 fg_mv_at(M motion, float2 mv_to_out, float2 pos, float2 sz) {
  float2 ms = float2(float(motion.get_width()), float(motion.get_height()));
  float2 g = clamp(pos * ms / sz, float2(0.0f), ms - 1.0f);
  float4 raw = motion.read(uint2(g));
  float2 mv = float2(raw.x, raw.y) * mv_to_out;
  return (all(isfinite(mv)) && all(abs(mv) <= float2(8192.0f))) ? mv : float2(0.0f);
}

// 3x3 color box around c (finite taps only). lo/hi start at +inf/-inf; an empty box stays lo > hi.
template<typename T> inline void fg_box(T t, int2 c, thread float3 &lo, thread float3 &hi) {
  for (int dy = -1; dy <= 1; ++dy) {
    for (int dx = -1; dx <= 1; ++dx) {
      float3 q = fg_px(t, c + int2(dx, dy));
      if (all(isfinite(q))) { lo = min(lo, q); hi = max(hi, q); }
    }
  }
}

// `generated` has its own type G so that a kernel can pass other views for prev / curr while generated stays the texture.
template<typename T, typename G, typename M>
inline float3 fg_guard_px(T prev, T curr, G generated, M motion, FgGuardArgs ga, uint2 p) {
  float3 v = fg_c3(generated.read(p));
  if (!all(isfinite(v))) {
    float3 a = fg_c3(prev.read(p)), b = fg_c3(curr.read(p));
    v = all(isfinite(b)) ? b : (all(isfinite(a)) ? a : float3(0.0f));
  }
  if ((ga.flags & 2u) == 0u) return v;

  // A colour no real frame has anywhere near this pixel is a displaced copy (a car rear / shadow / phone dragged over the road, a dark
  // fragment left on the sky).
  constexpr float nmargin = 0.04f;
  float2 sz = float2(float(generated.get_width()), float(generated.get_height()));
  float3 nmin = float3(INFINITY), nmax = float3(-INFINITY);
  int2 end = int2(sz) - 1;
  for (int dy = -1; dy <= 1; ++dy) {
    for (int dx = -1; dx <= 1; ++dx) {
      uint2 q = uint2(clamp(int2(p) + int2(dx, dy), int2(0), end));
      float3 qa = fg_c3(prev.read(q)), qb = fg_c3(curr.read(q));
      if (all(isfinite(qa))) { nmin = min(nmin, qa); nmax = max(nmax, qa); }
      if (all(isfinite(qb))) { nmin = min(nmin, qb); nmax = max(nmax, qb); }
    }
  }
  if (!all(nmin <= nmax)) return v;
  float3 vs = clamp(v, nmin - nmargin, nmax + nmargin);
  if ((ga.flags & 8u) != 0u) {
    // Bit 3: "near this pixel" follows the content. The t = 0.5 content at p came from p + mv/2 in prev and goes to p - mv/2 in curr; mv
    // is found by one fixed-point step from this pixel's own guide motion (the guide grid is indexed by current-frame position). A value
    // found in both real frames along that motion (3x3 of prev at p + mv/2 intersected with 3x3 of curr at p - mv/2) is the moved
    // content, not a copy, and is kept. A screen-static copy over a moving road is present in at most one of the two neighbourhoods and
    // stays clipped. A static pixel (|mv/2| < 0.5) keeps the plain clamp's result.
    float2 pc = float2(p) + 0.5f;
    float2 m0 = fg_mv_at(motion, ga.mv_to_out, pc, sz);
    float2 hm = 0.5f * fg_mv_at(motion, ga.mv_to_out, pc - 0.5f * m0, sz);
    if (length(hm) >= 0.5f) {
      int2 ia = int2(clamp(pc + hm, float2(0.5f), sz - 0.5f));
      int2 ib = int2(clamp(pc - hm, float2(0.5f), sz - 0.5f));
      float3 pl = float3(INFINITY), ph = float3(-INFINITY), cl = float3(INFINITY), ch = float3(-INFINITY);
      fg_box(prev, ia, pl, ph);
      fg_box(curr, ib, cl, ch);
      float3 il = max(pl, cl), ih = min(ph, ch);
      if (all(il <= ih)) {
        float dv = fg_maxabs(clamp(v, il - nmargin, ih + nmargin) - v);
        vs = mix(vs, v, 1.0f - smoothstep(0.0f, 4.0f / 255.0f, dv));
      }
    }
  }
  return vs;
}
)
