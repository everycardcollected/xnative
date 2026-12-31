// The frame generation guard and the composite in one pass (fg_guard_comp), on the CPU: the very text of the kernel (src/exec/exec_p2_fuse_core.h,
// src/exec/exec_fg_guard_core.h) as C++, against a model of the two passes fg_guard -> texture (BGRA8Unorm / RGBA16Float) -> comp2d. (1)
// p2_store_load equals the MSL rules for texture conversion (all values for the 8-bit read and the rounding; half floats against a model by bits).
// (2) The pixel is bit for bit that of the two passes, over flags, alpha, sRGB, NaN, Inf and values out of range. (3) The statements copied from
// comp2d are still the same text. (4) The host's decision (exec_p2_fuse.h).
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include "fg_msl_shim.h"

namespace msl {
typedef _Float16 half;
inline float rint(float v) { return std::nearbyint(v); }
inline float floor(float v) { return std::floor(v); }
inline float fma(float a, float b, float c) { return std::fma(a, b, c); }
inline float3 fma(float3 a, float3 b, float3 c) { return float3(fma(a.x, b.x, c.x), fma(a.y, b.y, c.y), fma(a.z, b.z, c.z)); }
inline float3 saturate(float3 v) { return float3(saturate(v.x), saturate(v.y), saturate(v.z)); }
inline float3 pow(float3 a, float3 b) { return float3(std::pow(a.x, b.x), std::pow(a.y, b.y), std::pow(a.z, b.z)); }
inline float3 select(float3 a, float3 b, bool3 c) { return float3(c.x ? b.x : a.x, c.y ? b.y : a.y, c.z ? b.z : a.z); }
inline bool3 operator<=(float3 a, float s) { return bool3{a.x <= s, a.y <= s, a.z <= s}; }
#define XN_FG_CORE(...) __VA_ARGS__
#include "exec_p2_fuse_core.h"
#undef XN_FG_CORE
}  // namespace msl
#include "exec_p2_fuse.h"
#include "xn_gap_diag.h"

using namespace msl;

static int g_fail = 0;
static long long g_checks = 0;
#define CHECK(cond, ...) do { ++g_checks; if (!(cond)) { if (++g_fail <= 40) { std::printf("FAIL %s:%d: ", __FILE__, __LINE__); \
  std::printf(__VA_ARGS__); std::printf("\n"); } } } while (0)

static uint32_t bits(float f) { uint32_t u; std::memcpy(&u, &f, 4); return u; }
static float from_bits(uint32_t u) { float f; std::memcpy(&f, &u, 4); return f; }
static bool same(float a, float b) { return bits(a) == bits(b) || (std::isnan(a) && std::isnan(b)); }
static bool same3(float3 a, float3 b) { return same(a.x, b.x) && same(a.y, b.y) && same(a.z, b.z); }

// the model of the texture conversions 8-bit unorm read: the float nearest to k / 255 (ties impossible: k / 255 is never a float midpoint for k in
// 1..254).
static float ref_unorm8_read(uint32_t k) {
  double x = (double)k / 255.0;
  float q = (float)x, best = q;
  double be = std::fabs((double)q * 255.0 - (double)k);   // exact: 24 x 8 bit product fits a double
  for (float c : {std::nextafter(q, -1.0f), std::nextafter(q, 2.0f)}) {
    double e = std::fabs((double)c * 255.0 - (double)k);
    if (e < be) { be = e; best = c; }
  }
  return best;
}
// 8-bit unorm write (MSL): NaN -> 0, clamp to [0, 1], round to nearest even. exact = round the exact product.
static uint32_t ref_unorm8_write(float f, bool exact) {
  if (!(f > 0.0f)) return 0u;
  if (f > 1.0f) f = 1.0f;
  double k = exact ? std::nearbyint((double)f * 255.0) : (double)std::nearbyint(f * 255.0f);
  return (uint32_t)k;
}
// float -> half (round to nearest even, overflow -> inf, NaN kept, subnormals kept) -> float, by bit manipulation.
static float ref_half_rt(float f) {
  uint32_t u = bits(f), sign = u & 0x80000000u, a = u & 0x7fffffffu;
  uint16_t h;
  if (a >= 0x7f800000u) {
    h = (uint16_t)((sign >> 16) | (a > 0x7f800000u ? 0x7e00u : 0x7c00u));
  } else if (a >= 0x477ff000u) {   // >= 65520: rounds to inf
    h = (uint16_t)((sign >> 16) | 0x7c00u);
  } else if (a >= 0x38800000u) {   // normal half range (>= 2^-14)
    uint32_t m = a - 0x38000000u;  // rebias exponent 127 -> 15
    uint32_t r = m >> 13, rem = m & 0x1fffu;
    if (rem > 0x1000u || (rem == 0x1000u && (r & 1u))) r++;
    h = (uint16_t)((sign >> 16) | r);
  } else {                          // subnormal half or zero
    int e = (int)(a >> 23);
    if (e < 102) {
      h = (uint16_t)(sign >> 16);   // below half the smallest subnormal (2^-25): rounds to zero
    } else {
      uint32_t m = (a & 0x7fffffu) | 0x800000u;
      int sh = 126 - e;             // value = m * 2^(e - 150); half subnormal unit = 2^-24
      uint32_t r = m >> sh, rem = m & ((1u << sh) - 1u), halfu = 1u << (sh - 1);
      if (rem > halfu || (rem == halfu && (r & 1u))) r++;
      h = (uint16_t)((sign >> 16) | r);
    }
  }
  uint32_t hs = (uint32_t)(h & 0x8000u) << 16, he = (h >> 10) & 0x1fu, hm = h & 0x3ffu, o;
  if (he == 0x1fu) o = hs | 0x7f800000u | (hm << 13);
  else if (he) o = hs | ((he + 112u) << 23) | (hm << 13);
  else if (hm) { int sh = 0; while (!(hm & 0x400u)) { hm <<= 1; sh++; } o = hs | ((uint32_t)(113 - sh) << 23) | ((hm & 0x3ffu) << 13); }
  else o = hs;
  return from_bits(o);
}
static float3 ref_store_load(float3 v, uint32_t quant) {
  if (quant == XN_P2_QUANT_HALF) return float3(ref_half_rt(v.x), ref_half_rt(v.y), ref_half_rt(v.z));
  bool ex = quant == XN_P2_QUANT_UNORM8_EXACT;
  return float3(ref_unorm8_read(ref_unorm8_write(v.x, ex)), ref_unorm8_read(ref_unorm8_write(v.y, ex)),
                ref_unorm8_read(ref_unorm8_write(v.z, ex)));
}
// comp2d (exec_kernels.inc), has0 = 1, same-size read of t0, sharpen != 1, srgb0 = 0, then the UI plane.
static float3 ref_lin_to_srgb(float3 x) {
  float r[3] = {x.x, x.y, x.z};
  for (float &c : r) {
    c = c < 0.0f ? 0.0f : (c > 1.0f ? 1.0f : c);
    if (std::isnan(c)) c = 0.0f;
    float lo = c * 12.92f;
    float hi = 1.055f * std::pow(std::fmax(c, 1e-7f), 1.0f / 2.4f) - 0.055f;
    c = c <= 0.0031308f ? lo : hi;
  }
  return float3(r[0], r[1], r[2]);
}
static float3 ref_comp2d(float4 t0_texel, uint has1, uint srgb1, float4 ui) {
  float c[3] = {t0_texel.x, t0_texel.y, t0_texel.z};
  if (has1) {
    float3 u(ui.x, ui.y, ui.z);
    if (srgb1) u = ref_lin_to_srgb(u);
    float uu[3] = {u.x, u.y, u.z};
    for (int i = 0; i < 3; i++) c[i] = std::fma(c[i], 1.0f - ui.w, uu[i]);
  }
  return float3(c[0], c[1], c[2]);
}

// 1. text guard: the fused kernel copies comp2d's statements
static std::string slurp(const char *p) {
  std::ifstream f(p);
  std::stringstream ss;
  ss << f.rdbuf();
  std::string s = ss.str(), o;
  bool sp = false;
  for (char c : s) { bool w = c == ' ' || c == '\n' || c == '\t' || c == '\r'; if (w) { if (!sp) o += ' '; sp = true; } else { o += c; sp = false; } }
  return o;
}
static void test_text_guard() {
  std::string kern = slurp("src/exec/exec_kernels.inc"), core = slurp("src/exec/exec_p2_fuse_core.h");
  std::string fg = slurp("src/exec/exec_fg.inc");
  CHECK(!kern.empty() && !core.empty() && !fg.empty(), "run from the repo root (sources not found)");
  size_t c2 = kern.find("kernel void comp2d(");
  CHECK(c2 != std::string::npos, "comp2d not found");
  std::string comp2d = c2 == std::string::npos ? "" : kern.substr(c2, kern.find("kernel void", c2 + 10) - c2);
  size_t fgc = fg.find("kernel void fg_guard_comp(");
  CHECK(fgc != std::string::npos, "fg_guard_comp not found");
  std::string fused = fgc == std::string::npos ? "" : fg.substr(fgc, fg.find("kernel void", fgc + 10) - fgc);
  const char *srgb[] = {"x = saturate(x);", "float3 lo = x * 12.92f;",
                        "float3 hi = 1.055f * pow(max(x, float3(1e-7f)), float3(1.0f / 2.4f)) - 0.055f;",
                        "return select(hi, lo, x <= 0.0031308f);"};
  size_t ls = kern.find("static inline float3 comp_lin_to_srgb(");
  std::string lin = ls == std::string::npos ? "" : kern.substr(ls, kern.find('}', ls) - ls);
  for (const char *l : srgb) {
    CHECK(lin.find(l) != std::string::npos, "comp_lin_to_srgb drifted: %s", l);
    CHECK(core.find(l) != std::string::npos, "p2_lin_to_srgb lacks: %s", l);
  }
  const char *shared[] = {
      "if (gid.x >= p.dw || gid.y >= p.dh) return;",
      "constexpr sampler s(mag_filter::linear, min_filter::linear, address::clamp_to_edge);",
      "const float2 inv_dim = 1.0f / float2(float(p.dw), float(p.dh));",
      "const float2 uv = (float2(gid) + 0.5f) * inv_dim;",
      "float4 ui = (t1.get_width() == p.dw && t1.get_height() == p.dh) ? t1.read(gid) : t1.sample(s, uv);"};
  for (const char *l : shared) {
    CHECK(comp2d.find(l) != std::string::npos, "comp2d drifted: %s", l);
    CHECK(fused.find(l) != std::string::npos, "fg_guard_comp lacks comp2d's: %s", l);
  }
  CHECK(comp2d.find("if (p.srgb1) ui.rgb = comp_lin_to_srgb(ui.rgb);") != std::string::npos, "comp2d srgb1 drifted");
  CHECK(comp2d.find("c.rgb = fma(c.rgb, 1.0f - ui.a, ui.rgb);") != std::string::npos, "comp2d blend drifted");
  CHECK(comp2d.find("dst.write(float4(c.rgb, 1.0f), gid);") != std::string::npos, "comp2d write drifted");
  CHECK(core.find("return fma(c, float3(1.0f - ui.w), u);") != std::string::npos, "p2_ui_over blend drifted");
  CHECK(fused.find("dst.write(float4(c, 1.0f), gid);") != std::string::npos, "fg_guard_comp write drifted");
  // fg_guard writes float4(guard, 1) to 'guarded'; comp2d reads it back with t0.read(gid) when sizes match.
  CHECK(fg.find("dst.write(float4(fg_guard_px(prev, curr, generated, motion, ga, p), 1.0f), p);") != std::string::npos,
        "fg_guard drifted");
  CHECK(comp2d.find("c = same ? t0.read(gid) : t0.sample(s, uv);") != std::string::npos, "comp2d t0 read drifted");
}

// 2. the conversions
static void test_unorm8_read_exhaustive() {
  for (uint32_t k = 0; k < 256; k++) {
    float got = p2_unorm8_load((float)k), want = ref_unorm8_read(k);
    CHECK(same(got, want), "unorm8 load k=%u got %08x want %08x", k, bits(got), bits(want));
  }
  CHECK(bits(p2_unorm8_load(0.0f)) == 0u, "k=0 must read +0");
  CHECK(p2_unorm8_load(255.0f) == 1.0f, "k=255 must read 1");
}
static void test_unorm8_write() {
  // Edge cases for both rules.
  const float edge[] = {0.0f, -0.0f, -1.0f, 1.0f, 2.0f, INFINITY, -INFINITY, NAN, -NAN, 0.5f / 255.0f, 1.5f / 255.0f,
                        254.5f / 255.0f, 1e-30f, 0.999999f, std::nextafter(1.0f, 0.0f)};
  for (float f : edge) {
    for (uint32_t q : {0u, 2u}) {
      float got = p2_unorm8_code(f, q);
      uint32_t want = ref_unorm8_write(f, q == 2u);
      CHECK(bits(got) == bits((float)want), "unorm8 code f=%08x q=%u got %g want %u", bits(f), q, got, want);
    }
  }
  // Exhaustive over [0, 1]: quant 0 = RTNE of the float product, quant 2 = RTNE of the exact product.
  uint64_t diff02 = 0;
  for (uint32_t u = 0; u <= 0x3f800000u; u++) {
    float f = from_bits(u);
    float k0 = p2_unorm8_code(f, 0u), k2 = p2_unorm8_code(f, 2u);
    uint32_t w0 = ref_unorm8_write(f, false), w2 = ref_unorm8_write(f, true);
    if ((uint32_t)k0 != w0 || (uint32_t)k2 != w2) {
      CHECK(false, "unorm8 code f=%08x q0 %g/%u q2 %g/%u", u, k0, w0, k2, w2);
    }
    diff02 += (k0 != k2);
  }
  ++g_checks;
  std::printf("  unorm8 write: all %u floats in [0, 1] match the model for both rules; float-product vs exact-product "
              "rounding differ on %llu of them (ties of f * 255)\n", 0x3f800001u, (unsigned long long)diff02);
}
static void test_half() {
  uint64_t n = 0;
  for (uint64_t u = 0; u <= 0xffffffffull; u += 4093u) {   // ~1M samples over every exponent, both signs
    float f = from_bits((uint32_t)u);
    float got = p2_half_rt(f), want = ref_half_rt(f);
    CHECK(same(got, want), "half f=%08x got %08x want %08x", (uint32_t)u, bits(got), bits(want));
    n++;
  }
  const float edge[] = {65504.0f, 65519.99f, 65520.0f, 1e9f, -65520.0f, 5.96046448e-8f, 2.98023224e-8f, 2.98023225e-8f,
                        6.1035156e-5f, 6.09e-5f, -0.0f, 0.0f, INFINITY, -INFINITY, NAN, 1.0f / 3.0f};
  for (float f : edge) CHECK(same(p2_half_rt(f), ref_half_rt(f)), "half edge %08x: %08x vs %08x", bits(f),
                             bits(p2_half_rt(f)), bits(ref_half_rt(f)));
  std::printf("  half store/load: %llu sampled floats + edges match the bit-level RTNE model\n", (unsigned long long)n);
}

// 3. fused pixel == fg_guard -> 'guarded' -> comp2d
struct Rng { uint64_t s; uint32_t u() { s = s * 6364136223846793005ull + 1442695040888963407ull; return (uint32_t)(s >> 33); }
             float f() { return (float)(u() & 0xffffffu) / 16777216.0f; } };
static float wild(Rng &r, float v) {   // occasionally out-of-range / non-finite
  uint32_t k = r.u() % 64u;
  if (k == 0) return NAN;
  if (k == 1) return INFINITY;
  if (k == 2) return -INFINITY;
  if (k == 3) return -0.25f * v;
  if (k == 4) return 1.0f + 3.0f * v;   // HDR
  if (k == 5) return -0.0f;
  return v;
}
static void test_pixels() {
  enum { W = 37, H = 23, MW = 19, MH = 12 };
  const uint32_t flag_set[] = {0u, 1u, 2u, 3u, 5u, 7u, 8u, 10u, 13u, 15u};
  const float alphas[] = {0.0f, 0.5f, 1.0f, -1.0f /* random */};
  long long px = 0;
  for (uint32_t seed = 1; seed <= 6; seed++) {
    Rng r{seed * 0x9e3779b97f4a7c15ull};
    ShimTex prev(W, H, float4()), curr(W, H, float4()), gen(W, H, float4()), motion(MW, MH, float4()),
        ui(W, H, float4());
    for (uint32_t y = 0; y < H; y++)
      for (uint32_t x = 0; x < W; x++) {
        // Mostly smooth content with a moving edge and a thin line, so the guard's branches all fire.
        float base = 0.3f + 0.4f * (float)((x + 2 * y) % 7) / 7.0f;
        float edge = (x + seed) % 11 < 5 ? 0.9f : 0.1f;
        prev.at(x, y) = float4(wild(r, base), wild(r, edge), r.f(), 1.0f);
        curr.at(x, y) = float4(wild(r, base + 0.02f), wild(r, (x + seed + 3) % 11 < 5 ? 0.9f : 0.1f), r.f(), 1.0f);
        float g = (x == (seed * 5) % W) ? 0.97f : 0.5f * (base + edge);   // thin bright line in the generated frame
        gen.at(x, y) = float4(wild(r, g), wild(r, r.f()), wild(r, 0.5f), 1.0f);
      }
    for (uint32_t y = 0; y < MH; y++)
      for (uint32_t x = 0; x < MW; x++) {
        float mx = ((float)(r.u() % 41) - 20.0f) * 0.5f, my = ((float)(r.u() % 21) - 10.0f) * 0.5f;
        uint32_t k = r.u() % 50u;
        if (k == 0) mx = NAN; else if (k == 1) my = INFINITY; else if (k == 2) mx = 9000.0f;
        motion.at(x, y) = float4(mx, my, 0.0f, 0.0f);
      }
    for (float a : alphas) {
      for (uint32_t y = 0; y < H; y++)
        for (uint32_t x = 0; x < W; x++) {
          float al = a >= 0.0f ? a : r.f();
          ui.at(x, y) = float4(r.f() * al, r.f() * al, r.f() * al, al);   // premultiplied UI
        }
      for (uint32_t flags : flag_set) {
        FgGuardArgs ga;
        ga.mv_to_out = float2(2.0f * (float)W / (float)(2 * MW), 2.0f * (float)H / (float)(2 * MH));
        ga.flags = flags;
        ga.pad = 0;
        for (uint32_t quant : {0u, 1u, 2u}) {
          for (uint32_t has1 : {0u, 1u}) {
            for (uint32_t srgb1 : {0u, 1u}) {
              FgCompArgs p;
              p.ga = ga; p.has1 = has1; p.srgb1 = srgb1; p.dw = W; p.dh = H; p.quant = quant;
              p.pad0 = p.pad1 = p.pad2 = 0;
              for (uint32_t y = 0; y < H; y++)
                for (uint32_t x = 0; x < W; x++) {
                  float3 g = fg_guard_px(prev, curr, gen, motion, ga, uint2(x, y));
                  // Unfused: fg_guard writes float4(g, 1) to 'guarded'; comp2d reads it back, then composites t1.
                  float3 st = ref_store_load(g, quant);
                  float3 want = ref_comp2d(float4(st, 1.0f), has1, srgb1, ui.read(uint2(x, y)));
                  // Fused (the fg_guard_comp body).
                  float3 c = p2_store_load(fg_guard_px(prev, curr, gen, motion, p.ga, uint2(x, y)), p.quant);
                  if (p.has1) c = p2_ui_over(c, ui.read(uint2(x, y)), p.srgb1);
                  CHECK(same3(c, want), "seed=%u a=%g flags=%u q=%u has1=%u srgb1=%u (%u,%u): fused %08x %08x %08x "
                        "unfused %08x %08x %08x", seed, (double)a, flags, quant, has1, srgb1, x, y, bits(c.x), bits(c.y),
                        bits(c.z), bits(want.x), bits(want.y), bits(want.z));
                  px++;
                }
            }
          }
        }
      }
    }
  }
  std::printf("  fused vs unfused: %lld pixels (flags 0..15: off / C2 / C2 + motion-compensated keep, retired bits 0 and 2 ignored, alpha "
              "0/0.5/1/random, sRGB1 0/1, has1 0/1, unorm8 both rules + half, NaN/Inf/HDR/-0 inputs)\n", px);
}

// 4. host gate
static void test_gate() {
  XnP2FuseIn base = {1, 1, 1, 0, 0, 0, 0u, 1920u, 1080u, 1920u, 1080u, 1920u, 1080u, XN_P2_SCENE_UNORM8};
  CHECK(xn_p2_fuse_ok(&base), "base 1080p SDR path must fuse");
  XnP2FuseIn t = base; t.scene_kind = XN_P2_SCENE_HALF; CHECK(xn_p2_fuse_ok(&t), "HDR scene must fuse");
  for (uint32_t sh : {0u, 2u, 3u}) { t = base; t.sharpen = sh; CHECK(xn_p2_fuse_ok(&t), "sharpen %u must fuse", sh); }
  t = base; t.sharpen = 1u; CHECK(!xn_p2_fuse_ok(&t), "sharpen 1 (RCAS reads neighbours) must not fuse");
  t = base; t.enabled = 0; CHECK(!xn_p2_fuse_ok(&t), "fusion disabled");
  t = base; t.have_pipe = 0; CHECK(!xn_p2_fuse_ok(&t), "no pipeline");
  t = base; t.have_idst = 0; CHECK(!xn_p2_fuse_ok(&t), "no idst");
  t = base; t.title = 1; CHECK(!xn_p2_fuse_ok(&t), "title isolation");
  t = base; t.spatial = 1; CHECK(!xn_p2_fuse_ok(&t), "spatial");
  t = base; t.mfx_post = 1; CHECK(!xn_p2_fuse_ok(&t), "mfx_post");
  t = base; t.scene_w = 1600u; CHECK(!xn_p2_fuse_ok(&t), "scene narrower than the composite (comp2d samples)");
  t = base; t.scene_h = 900u; CHECK(!xn_p2_fuse_ok(&t), "scene shorter than the composite");
  t = base; t.idst_w = 3456u; CHECK(!xn_p2_fuse_ok(&t), "idst size mismatch");
  t = base; t.scene_kind = XN_P2_SCENE_OTHER; CHECK(!xn_p2_fuse_ok(&t), "unknown scene format");
  CHECK(xn_p2_fuse_quant(XN_P2_SCENE_HALF) == XN_P2_QUANT_HALF, "half scene stores as half");
  CHECK(xn_p2_fuse_quant(XN_P2_SCENE_UNORM8) == XN_P2_QUANT_UNORM8, "unorm8 default rule");
  CHECK(sizeof(FgCompArgs) == 48 && sizeof(FgGuardArgs) == 16, "FgCompArgs layout (host: exec_metal.m)");
}
static void test_gap_diag_env() {
  setenv("XNATIVE_GAP_DIAG", "1", 1);
  CHECK(xnGapDiagMinNs() == 500000u, "XNATIVE_GAP_DIAG=1 -> 500 us default threshold");
  CHECK(xnGapNowNs() > 0u, "clock");
}

int main() {
  std::printf("test_p2_fuse_math\n");
  test_text_guard();
  test_gate();
  test_gap_diag_env();
  test_unorm8_read_exhaustive();
  test_half();
  test_pixels();
  test_unorm8_write();
  std::printf("%s: %lld checks, %d failures\n", g_fail ? "FAIL" : "PASS", g_checks, g_fail);
  return g_fail ? 1 : 0;
}
