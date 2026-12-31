// Minimal Metal Shading Language subset in C++ so src/exec/exec_fg_guard_core.h (the fg_guard per-pixel logic) can
// run on the CPU unchanged. Only what the core uses: float2/3/4, int2, uint2, bool2/3, component-wise arithmetic and
// comparisons, and abs/min/max/clamp/saturate/smoothstep/mix/select/isfinite/all/any/dot/length. Semantics follow MSL
// (select(a, b, c) = c ? b : a; vector comparisons are component-wise).
#pragma once
#include <cmath>
#include <cstdint>
#include <vector>

// Everything lives in namespace msl so the global C math overloads (abs, isfinite) cannot collide.
namespace msl {
typedef unsigned int uint;

struct bool2 { bool x, y; };
struct bool3 { bool x, y, z; };
struct uint2;
struct int2;
struct float2 {
  float x, y;
  constexpr float2() : x(0), y(0) {}
  constexpr explicit float2(float s) : x(s), y(s) {}
  constexpr float2(float a, float b) : x(a), y(b) {}
  explicit float2(const uint2 &);
  explicit float2(const int2 &);
};
struct int2 {
  int x, y;
  constexpr int2() : x(0), y(0) {}
  constexpr explicit int2(int s) : x(s), y(s) {}
  constexpr int2(int a, int b) : x(a), y(b) {}
  explicit int2(const uint2 &);
  explicit int2(const float2 &f) : x((int)f.x), y((int)f.y) {}
};
struct uint2 {
  uint x, y;
  constexpr uint2() : x(0), y(0) {}
  constexpr explicit uint2(uint s) : x(s), y(s) {}
  constexpr uint2(uint a, uint b) : x(a), y(b) {}
  explicit uint2(const int2 &i) : x((uint)i.x), y((uint)i.y) {}
  explicit uint2(const float2 &f) : x((uint)f.x), y((uint)f.y) {}
};
inline float2::float2(const uint2 &u) : x((float)u.x), y((float)u.y) {}
inline float2::float2(const int2 &i) : x((float)i.x), y((float)i.y) {}
inline int2::int2(const uint2 &u) : x((int)u.x), y((int)u.y) {}
struct float3 {
  float x, y, z;
  constexpr float3() : x(0), y(0), z(0) {}
  constexpr explicit float3(float s) : x(s), y(s), z(s) {}
  constexpr float3(float a, float b, float c) : x(a), y(b), z(c) {}
};
struct float4 {
  float x, y, z, w;
  constexpr float4() : x(0), y(0), z(0), w(0) {}
  constexpr float4(float a, float b, float c, float d) : x(a), y(b), z(c), w(d) {}
  constexpr float4(float3 v, float d) : x(v.x), y(v.y), z(v.z), w(d) {}
};

#define XN_V2OP(T, op) \
  inline T operator op(T a, T b) { return T(a.x op b.x, a.y op b.y); } \
  inline T operator op(T a, decltype(T().x) s) { return T(a.x op s, a.y op s); } \
  inline T operator op(decltype(T().x) s, T a) { return T(s op a.x, s op a.y); }
#define XN_V3OP(op) \
  inline float3 operator op(float3 a, float3 b) { return float3(a.x op b.x, a.y op b.y, a.z op b.z); } \
  inline float3 operator op(float3 a, float s) { return float3(a.x op s, a.y op s, a.z op s); } \
  inline float3 operator op(float s, float3 a) { return float3(s op a.x, s op a.y, s op a.z); }
XN_V2OP(float2, +) XN_V2OP(float2, -) XN_V2OP(float2, *) XN_V2OP(float2, /)
XN_V2OP(int2, +) XN_V2OP(int2, -)
XN_V2OP(uint2, +) XN_V2OP(uint2, -)
XN_V3OP(+) XN_V3OP(-) XN_V3OP(*) XN_V3OP(/)
#undef XN_V2OP
#undef XN_V3OP
inline float2 operator-(float2 a) { return float2(-a.x, -a.y); }
inline float3 operator-(float3 a) { return float3(-a.x, -a.y, -a.z); }

#define XN_CMP(T, B, op) \
  inline B operator op(T a, T b) { return B{a.x op b.x, a.y op b.y}; } \
  inline B operator op(T a, decltype(T().x) s) { return B{a.x op s, a.y op s}; }
XN_CMP(float2, bool2, <) XN_CMP(float2, bool2, <=) XN_CMP(float2, bool2, >) XN_CMP(float2, bool2, >=)
XN_CMP(int2, bool2, <) XN_CMP(int2, bool2, >=) XN_CMP(uint2, bool2, !=) XN_CMP(uint2, bool2, ==)
#undef XN_CMP
inline bool3 operator<=(float3 a, float3 b) { return bool3{a.x <= b.x, a.y <= b.y, a.z <= b.z}; }
inline bool3 operator>(float3 a, float3 b) { return bool3{a.x > b.x, a.y > b.y, a.z > b.z}; }

inline bool all(bool2 b) { return b.x && b.y; }
inline bool all(bool3 b) { return b.x && b.y && b.z; }
inline bool any(bool2 b) { return b.x || b.y; }
inline bool any(bool3 b) { return b.x || b.y || b.z; }

inline bool isfinite(float v) { return std::isfinite(v); }
inline bool2 isfinite(float2 v) { return bool2{std::isfinite(v.x), std::isfinite(v.y)}; }
inline bool3 isfinite(float3 v) { return bool3{std::isfinite(v.x), std::isfinite(v.y), std::isfinite(v.z)}; }

inline float abs(float v) { return std::fabs(v); }
inline float2 abs(float2 v) { return float2(std::fabs(v.x), std::fabs(v.y)); }
inline float3 abs(float3 v) { return float3(std::fabs(v.x), std::fabs(v.y), std::fabs(v.z)); }
inline float min(float a, float b) { return std::fmin(a, b); }
inline float max(float a, float b) { return std::fmax(a, b); }
inline float2 min(float2 a, float2 b) { return float2(min(a.x, b.x), min(a.y, b.y)); }
inline float2 max(float2 a, float2 b) { return float2(max(a.x, b.x), max(a.y, b.y)); }
inline float3 min(float3 a, float3 b) { return float3(min(a.x, b.x), min(a.y, b.y), min(a.z, b.z)); }
inline float3 max(float3 a, float3 b) { return float3(max(a.x, b.x), max(a.y, b.y), max(a.z, b.z)); }
inline uint2 min(uint2 a, uint2 b) { return uint2(a.x < b.x ? a.x : b.x, a.y < b.y ? a.y : b.y); }
inline int2 min(int2 a, int2 b) { return int2(a.x < b.x ? a.x : b.x, a.y < b.y ? a.y : b.y); }
inline int2 max(int2 a, int2 b) { return int2(a.x > b.x ? a.x : b.x, a.y > b.y ? a.y : b.y); }
inline float clamp(float v, float lo, float hi) { return min(max(v, lo), hi); }
inline float2 clamp(float2 v, float2 lo, float2 hi) { return min(max(v, lo), hi); }
inline float3 clamp(float3 v, float3 lo, float3 hi) { return min(max(v, lo), hi); }
inline int2 clamp(int2 v, int2 lo, int2 hi) { return min(max(v, lo), hi); }
inline float saturate(float v) { return clamp(v, 0.0f, 1.0f); }
inline float smoothstep(float e0, float e1, float x) {
  float t = saturate((x - e0) / (e1 - e0));
  return t * t * (3.0f - 2.0f * t);
}
inline float2 smoothstep(float2 e0, float2 e1, float2 x) {
  return float2(smoothstep(e0.x, e1.x, x.x), smoothstep(e0.y, e1.y, x.y));
}
inline float3 mix(float3 a, float3 b, float t) { return a + (b - a) * t; }
inline float2 select(float2 a, float2 b, bool2 c) { return float2(c.x ? b.x : a.x, c.y ? b.y : a.y); }
inline float dot(float2 a, float2 b) { return a.x * b.x + a.y * b.y; }
inline float dot(float3 a, float3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline float length(float2 v) { return std::sqrt(v.x * v.x + v.y * v.y); }

// texture2d<float, access::read> stand-in: row-major RGBA, read() of an out-of-range texel is a test bug.
struct ShimTex {
  uint w = 0, h = 0;
  std::vector<float4> px;
  ShimTex() = default;
  ShimTex(uint w_, uint h_, float4 fill) : w(w_), h(h_), px((size_t)w_ * h_, fill) {}
  uint get_width() const { return w; }
  uint get_height() const { return h; }
  float4 read(uint2 p) const { return px[(size_t)p.y * w + p.x]; }
  float4 &at(uint x, uint y) { return px[(size_t)y * w + x]; }
};

#define thread
#define XN_FG_CORE(...) __VA_ARGS__
#include "exec_fg_guard_core.h"
#undef XN_FG_CORE
#undef thread
}  // namespace msl
