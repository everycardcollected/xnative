// The frame generation guard in tiles (fg_guard_tiled / fg_guard_comp_tiled) and the composite of two pictures at once (comp2d_pair), on the CPU. (1)
// The kernel's own text (src/exec/exec_p2_tiled_core.h: FgTile, fg_tile_load), run as the kernel runs it (16x16 groups, 256 threads load an 18x18
// window, a barrier, then the guard), gives bit for bit the output of the untiled kernel at every pixel: partial groups at the edges, pictures
// smaller than a group, every combination of flags, reads along the motion inside and outside the window, NaN / Inf / -0 / HDR. (2) How many texture
// reads the tiles save. (3) The statements copied from fg_guard, fg_guard_comp and comp2d are still the same text. (4) The host's decisions
// (exec_p2_tiled.h, xn_p2_fuse_why). (5) comp2d_pair_fast has comp_upscale_cr's statements with the taps shared by both
// pictures, and xn_p2_pair_fast_ok admits only the case it is written for.
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>
#include "fg_msl_shim.h"

namespace msl {
inline uint2 operator*(uint2 a, uint s) { return uint2(a.x * s, a.y * s); }
#define threadgroup
#define XN_FG_CORE(...) __VA_ARGS__
#include "exec_p2_tiled_core.h"
#undef XN_FG_CORE
#undef threadgroup
}  // namespace msl
#include "exec_p2_fuse.h"
#include "exec_p2_tiled.h"

using namespace msl;

static int g_fail = 0;
static long long g_bad_px = 0;   // tiled != untiled pixels over all images
static long long g_checks = 0;
#define CHECK(cond, ...) do { ++g_checks; if (!(cond)) { if (++g_fail <= 40) { std::printf("FAIL %s:%d: ", __FILE__, __LINE__); \
  std::printf(__VA_ARGS__); std::printf("\n"); } } } while (0)

static uint32_t bits(float f) { uint32_t u; std::memcpy(&u, &f, 4); return u; }
static bool same3(float3 a, float3 b) { return bits(a.x) == bits(b.x) && bits(a.y) == bits(b.y) && bits(a.z) == bits(b.z); }

// A texture handle (by reference, like an MSL texture argument) that counts its reads.
struct TexRef {
  const ShimTex *t;
  long long *reads;
  uint get_width() const { return t->get_width(); }
  uint get_height() const { return t->get_height(); }
  float4 read(uint2 p) const {
    if (p.x >= t->w || p.y >= t->h) { std::printf("FATAL out-of-range read (%u,%u) of %ux%u\n", p.x, p.y, t->w, t->h); std::exit(2); }
    ++*reads;
    return t->read(p);
  }
};

struct Rng {
  uint64_t s;
  uint32_t next() { s ^= s << 13; s ^= s >> 7; s ^= s << 17; return (uint32_t)(s >> 16); }
  float unit() { return (float)(next() & 0xffffffu) / 16777216.0f; }
  float range(float a, float b) { return a + (b - a) * unit(); }
};

// Scene content: smooth gradients with hard edges, blocks that move between prev and curr, a few thin lines in the
// interpolated frame, and sprinkled special values (NaN, +/-Inf, -0, HDR > 1, negatives).
struct Scene {
  ShimTex prev, curr, gen, motion;
  Scene(uint w, uint h, uint mw, uint mh, uint64_t seed) : prev(w, h, float4()), curr(w, h, float4()), gen(w, h, float4()),
                                                             motion(mw, mh, float4()) {
    Rng r{seed * 0x9e3779b97f4a7c15ull + 1u};
    const float bx = r.range(0.0f, (float)w), by = r.range(0.0f, (float)h), shift = r.range(-6.0f, 6.0f);
    for (uint y = 0; y < h; ++y) {
      for (uint x = 0; x < w; ++x) {
        float g = 0.15f + 0.6f * (float)((x * 7u + y * 3u) % 97u) / 97.0f;
        bool in_p = std::fabs((float)x - bx) < 9.0f && std::fabs((float)y - by) < 6.0f;
        bool in_c = std::fabs((float)x - bx - shift) < 9.0f && std::fabs((float)y - by) < 6.0f;
        bool in_g = std::fabs((float)x - bx - 0.5f * shift) < 9.0f && std::fabs((float)y - by) < 6.0f;
        float4 bg(g, g * 0.9f, g * 0.8f, 1.0f), blk(0.95f, 0.9f, 0.2f, 1.0f);
        prev.at(x, y) = in_p ? blk : bg;
        float n = r.range(-2.0f, 2.0f) / 255.0f;
        curr.at(x, y) = in_c ? blk : float4(bg.x + n, bg.y, bg.z - n, 1.0f);
        float4 v = in_g ? blk : bg;
        if (r.unit() < 0.10f) v = float4(r.range(-0.2f, 1.4f), r.range(0.0f, 1.0f), r.range(0.0f, 1.0f), 1.0f);
        gen.at(x, y) = v;
      }
    }
    // Thin lines (one pixel wide) in the interpolated frame only (C2 clips them; flags 0 passes them).
    for (uint k = 0; k < 3u && h > 2u && w > 2u; ++k) {
      uint row = 1u + r.next() % (h - 2u);
      for (uint x = 0; x < w; ++x) gen.at(x, row) = float4(0.03f, 0.03f, 0.04f, 1.0f);
      uint col = 1u + r.next() % (w - 2u);
      for (uint y = 0; y < h; ++y) gen.at(col, y) = float4(0.97f, 0.97f, 0.97f, 1.0f);
    }
    const float specials[] = {NAN, INFINITY, -INFINITY, -0.0f, 3.5f, -0.25f, 1e30f};
    const size_t n_special = sizeof specials / sizeof specials[0];
    const uint n_sp = 1u + w * h / 97u;
    for (uint k = 0; k < n_sp; ++k) {
      ShimTex *t = k % 3u == 0u ? &prev : k % 3u == 1u ? &curr : &gen;
      float4 &px = t->at(r.next() % w, r.next() % h);
      float sv = specials[r.next() % n_special];
      switch (r.next() % 3u) { case 0: px.x = sv; break; case 1: px.y = sv; break; default: px.z = sv; break; }
    }
    // Guide motion (render px; mv_to_out scales it): static areas, small sub-pixel motion, large motion leaving the
    // 18x18 window, invalid values.
    for (uint y = 0; y < mh; ++y) {
      for (uint x = 0; x < mw; ++x) {
        float4 m;
        uint c = r.next() % 10u;
        if (c < 3u) m = float4(0, 0, 0, 0);
        else if (c < 6u) m = float4(r.range(-1.0f, 1.0f), r.range(-1.0f, 1.0f), 0, 0);
        else if (c < 9u) m = float4(r.range(-14.0f, 14.0f), r.range(-10.0f, 10.0f), 0, 0);
        else m = float4(r.next() & 1u ? NAN : 1e7f, r.range(-3.0f, 3.0f), 0, 0);
        motion.at(x, y) = m;
      }
    }
  }
};

struct Reads { long long untiled_pc = 0, tiled_pc = 0, tile_loads = 0, other = 0, pixels = 0; };

// One image: every pixel through the untiled guard and through the tiled kernel simulation; bitwise compare.
static void run_image(uint w, uint h, uint mw, uint mh, uint flags, uint64_t seed, Reads *rd, long long *px_checked) {
  Scene s(w, h, mw, mh, seed);
  long long n_pc_u = 0, n_pc_t = 0, n_load = 0, n_other = 0;
  TexRef prev_u{&s.prev, &n_pc_u}, curr_u{&s.curr, &n_pc_u}, gen{&s.gen, &n_other}, mot{&s.motion, &n_other};
  TexRef prev_t{&s.prev, &n_pc_t}, curr_t{&s.curr, &n_pc_t};
  TexRef prev_l{&s.prev, &n_load}, curr_l{&s.curr, &n_load};
  FgGuardArgs ga;
  ga.mv_to_out = float2((float)w / (float)mw, (float)h / (float)mh);
  ga.flags = flags;
  ga.pad = 0;
  std::vector<float3> ref((size_t)w * h);
  for (uint y = 0; y < h; ++y)
    for (uint x = 0; x < w; ++x) ref[(size_t)y * w + x] = fg_guard_px(prev_u, curr_u, gen, mot, ga, uint2(x, y));
  const long long other_untiled = n_other;
  n_other = 0;
  const uint gx = (w + 15u) / 16u, gy = (h + 15u) / 16u;
  CHECK(gx * 16u >= w && (gx - 1u) * 16u < w && gy * 16u >= h && (gy - 1u) * 16u < h, "group grid %ux%u for %ux%u", gx, gy, w, h);
  std::vector<unsigned char> seen((size_t)w * h, 0);
  float sp[972], sc[972];
  long long bad = 0;
  for (uint ty = 0; ty < gy; ++ty) {
    for (uint tx = 0; tx < gx; ++tx) {
      const uint2 tg(tx, ty);
      const int2 org = int2(tg * 16u) - int2(1);
      for (uint i = 0; i < 972u; ++i) { sp[i] = NAN; sc[i] = NAN; }   // poison: an unloaded entry would show up
      for (uint li = 0; li < 256u; ++li) {   // every thread of the group, in any order (disjoint entries)
        fg_tile_load(prev_l, sp, org, li, 256u);
        fg_tile_load(curr_l, sc, org, li, 256u);
      }
      // threadgroup_barrier
      for (uint li = 0; li < 256u; ++li) {
        const uint2 tid(li % 16u, li / 16u);
        const uint2 p = tg * 16u + tid;
        if (p.x >= w || p.y >= h) continue;
        const FgTile<TexRef> vp = {prev_t, sp, org}, vc = {curr_t, sc, org};
        float3 o = fg_guard_px(vp, vc, gen, mot, ga, p);
        size_t k = (size_t)p.y * w + p.x;
        ++seen[k];
        if (!same3(o, ref[k])) {
          if (++bad <= 3)
            CHECK(false, "%ux%u flags=%u seed=%llu px (%u,%u): tiled %08x,%08x,%08x vs %08x,%08x,%08x", w, h, flags,
                  (unsigned long long)seed, p.x, p.y, bits(o.x), bits(o.y), bits(o.z), bits(ref[k].x), bits(ref[k].y),
                  bits(ref[k].z));
        }
      }
    }
  }
  long long cover_bad = 0;
  for (unsigned char c : seen) cover_bad += c != 1u;
  CHECK(cover_bad == 0, "%ux%u: %lld pixels not written exactly once", w, h, cover_bad);
  CHECK(bad == 0, "%ux%u flags=%u: %lld mismatched pixels", w, h, flags, bad);
  g_bad_px += bad;
  CHECK(n_other == other_untiled, "%ux%u flags=%u: generated / motion reads changed (%lld vs %lld)", w, h, flags, n_other,
        other_untiled);
  g_checks += (long long)w * h;
  *px_checked += (long long)w * h;
  if (rd) {
    rd->untiled_pc += n_pc_u; rd->tiled_pc += n_pc_t; rd->tile_loads += n_load; rd->other += other_untiled;
    rd->pixels += (long long)w * h;
  }
}

static void test_tiled_guard() {
  long long px = 0;
  // Small and odd shapes: all 16 flag combinations, several seeds. Partial groups on every side, images narrower /
  // shorter than one group, exact multiples of 16.
  const uint sizes[][2] = {{1, 1}, {1, 17}, {17, 1}, {2, 2}, {15, 15}, {16, 16}, {17, 17}, {31, 33}, {32, 32}, {33, 31},
                           {48, 16}, {64, 48}, {67, 45}, {100, 7}};
  for (const auto &sz : sizes)
    for (uint flags = 0; flags < 16u; ++flags)
      for (uint64_t seed = 1; seed <= 3; ++seed) {
        uint mw = sz[0] > 1u ? (sz[0] + 1u) / 2u : 1u, mh = sz[1] > 1u ? (sz[1] + 1u) / 2u : 1u;
        run_image(sz[0], sz[1], mw, mh, flags, seed * 131u + flags + sz[0] * 7u + sz[1], nullptr, &px);
      }
  // The sizes in use: a 1920x1080 scene (guides 1120x624), 3456x1976 on a Retina display, 3840x2160; flags 10 (C2 and the keep along the motion) and
  // 2 (C2 alone).
  Reads rd15;
  run_image(1920, 1080, 1120, 624, 10u, 42u, &rd15, &px);
  run_image(1920, 1080, 1120, 624, 2u, 43u, nullptr, &px);
  run_image(3456, 1976, 1120, 624, 10u, 44u, nullptr, &px);
  run_image(3840, 2160, 1920, 1080, 10u, 45u, nullptr, &px);
  std::printf("  tiled fg_guard vs fg_guard: %lld pixels, %lld mismatched (14 small shapes x 16 flags x 3 seeds; "
              "1920x1080 flags 10/2, 3456x1976, 3840x2160)\n", px, g_bad_px);
  const double n = (double)rd15.pixels;
  std::printf("  1920x1080 flags 10 (synthetic content): prev/curr texture reads per pixel %.2f -> %.2f + %.2f tile "
              "loads; generated/motion reads %.2f (unchanged)\n", rd15.untiled_pc / n, rd15.tiled_pc / n,
              rd15.tile_loads / n, rd15.other / n);
  CHECK(rd15.tiled_pc + rd15.tile_loads < rd15.untiled_pc / 2, "tiles must at least halve the prev/curr reads");
}

// The tile view outside the guard: every in-image texel of a window reads back exactly; out-of-window texels fall
// through to the texture.
static void test_tile_view() {
  ShimTex t(23, 19, float4());
  for (uint y = 0; y < 19u; ++y)
    for (uint x = 0; x < 23u; ++x) t.at(x, y) = float4((float)x + 0.25f, (float)y - 0.5f, (float)(x * y), 7.0f);
  t.at(3, 4) = float4(NAN, -0.0f, INFINITY, 1.0f);
  long long n_tex = 0, n_load = 0;
  TexRef tr{&t, &n_tex}, tl{&t, &n_load};
  float s[972];
  for (uint ty = 0; ty < 2u; ++ty)
    for (uint tx = 0; tx < 2u; ++tx) {
      int2 org = int2(int(tx * 16u) - 1, int(ty * 16u) - 1);
      for (uint li = 0; li < 256u; ++li) fg_tile_load(tl, s, org, li, 256u);
      FgTile<TexRef> v = {tr, s, org};
      for (uint y = 0; y < 19u; ++y)
        for (uint x = 0; x < 23u; ++x) {
          long long before = n_tex;
          float4 a = v.read(uint2(x, y)), b = t.read(uint2(x, y));
          bool inside = (int)x >= org.x && (int)x < org.x + 18 && (int)y >= org.y && (int)y < org.y + 18;
          CHECK(same3(fg_c3(a), fg_c3(b)), "view (%u,%u) org (%d,%d)", x, y, org.x, org.y);
          CHECK((n_tex == before) == inside, "view (%u,%u) org (%d,%d): inside=%d but texture read=%d", x, y, org.x,
                org.y, inside, (int)(n_tex != before));
        }
    }
  CHECK(n_load == 4 * 324, "each group loads 324 texels (%lld)", n_load);
}

// text guards
static std::string slurp(const char *p) {
  std::ifstream f(p);
  std::stringstream ss;
  ss << f.rdbuf();
  std::string s = ss.str(), o;
  bool sp = false;
  for (char c : s) { bool w = c == ' ' || c == '\n' || c == '\t' || c == '\r'; if (w) { if (!sp) o += ' '; sp = true; } else { o += c; sp = false; } }
  return o;
}
static std::string section(const std::string &src, const char *start) {
  size_t a = src.find(start);
  if (a == std::string::npos) return "";
  size_t b = src.find("kernel void", a + 12);
  return src.substr(a, b == std::string::npos ? std::string::npos : b - a);
}
static void test_text_guard() {
  std::string kern = slurp("src/exec/exec_kernels.inc"), fg = slurp("src/exec/exec_fg.inc");
  CHECK(!kern.empty() && !fg.empty(), "run from the repo root (sources not found)");
  std::string comp2d = section(kern, "kernel void comp2d(");
  size_t pp = kern.find("static inline float4 comp_pair_plane(");
  std::string plane = pp == std::string::npos ? "" : kern.substr(pp, kern.find("kernel void comp2d_pair(", pp) - pp);
  std::string pair = section(kern, "kernel void comp2d_pair(");
  CHECK(!comp2d.empty() && !plane.empty() && !pair.empty(), "comp2d / comp_pair_plane / comp2d_pair not found");
  // comp2d's plane-0 statements; comp_pair_plane has them with p.has0 / p.dw / p.dh / p.sharpen / p.srgb0 as arguments.
  const char *plane0[][2] = {
      {"float4 c = float4(0.0f, 0.0f, 0.0f, 1.0f);", "float4 c = float4(0.0f, 0.0f, 0.0f, 1.0f);"},
      {"if (p.has0) {", "if (has0) {"},
      {"bool same = (t0.get_width() == p.dw && t0.get_height() == p.dh);", "bool same = (t0.get_width() == dw && t0.get_height() == dh);"},
      {"if (!same && p.sharpen >= 2u) {", "if (!same && sharpen >= 2u) {"},
      {"c = float4(comp_upscale_cr(t0, s, uv, p.sharpen), 1.0f);", "c = float4(comp_upscale_cr(t0, s, uv, sharpen), 1.0f);"},
      {"} else {", "} else {"},
      {"c = same ? t0.read(gid) : t0.sample(s, uv);", "c = same ? t0.read(gid) : t0.sample(s, uv);"},
      {"if (p.sharpen == 1u && same) c.rgb = comp_rcas(t0, gid, half3(c.rgb));", "if (sharpen == 1u && same) c.rgb = comp_rcas(t0, gid, half3(c.rgb));"},
      {"if (p.srgb0) c.rgb = comp_lin_to_srgb(c.rgb);", "if (srgb0) c.rgb = comp_lin_to_srgb(c.rgb);"}};
  for (const auto &l : plane0) {
    CHECK(comp2d.find(l[0]) != std::string::npos, "comp2d drifted: %s", l[0]);
    CHECK(plane.find(l[1]) != std::string::npos, "comp_pair_plane lacks comp2d's: %s", l[1]);
  }
  CHECK(plane.find("return c;") != std::string::npos, "comp_pair_plane return");
  const char *shared[] = {
      "if (gid.x >= p.dw || gid.y >= p.dh) return;",
      "constexpr sampler s(mag_filter::linear, min_filter::linear, address::clamp_to_edge);",
      "const float2 inv_dim = 1.0f / float2(float(p.dw), float(p.dh));",
      "const float2 uv = (float2(gid) + 0.5f) * inv_dim;",
      "float4 ui = (t1.get_width() == p.dw && t1.get_height() == p.dh) ? t1.read(gid) : t1.sample(s, uv);",
      "if (p.srgb1) ui.rgb = comp_lin_to_srgb(ui.rgb);"};
  for (const char *l : shared) {
    CHECK(comp2d.find(l) != std::string::npos, "comp2d drifted: %s", l);
    CHECK(pair.find(l) != std::string::npos, "comp2d_pair lacks comp2d's: %s", l);
  }
  CHECK(comp2d.find("c.rgb = fma(c.rgb, 1.0f - ui.a, ui.rgb);") != std::string::npos, "comp2d blend drifted");
  CHECK(pair.find("ca.rgb = fma(ca.rgb, 1.0f - ui.a, ui.rgb);") != std::string::npos, "comp2d_pair blend a");
  CHECK(pair.find("cb.rgb = fma(cb.rgb, 1.0f - ui.a, ui.rgb);") != std::string::npos, "comp2d_pair blend b");
  CHECK(comp2d.find("dst.write(float4(c.rgb, 1.0f), gid);") != std::string::npos, "comp2d write drifted");
  CHECK(pair.find("dsta.write(float4(ca.rgb, 1.0f), gid);") != std::string::npos, "comp2d_pair write a");
  CHECK(pair.find("dstb.write(float4(cb.rgb, 1.0f), gid);") != std::string::npos, "comp2d_pair write b");
  CHECK(pair.find("comp_pair_plane(t0a, s, uv, gid, p.has0a, p.srgb0a, p.dw, p.dh, p.sharpen);") != std::string::npos, "plane a args");
  CHECK(pair.find("comp_pair_plane(t0b, s, uv, gid, p.has0b, p.srgb0b, p.dw, p.dh, p.sharpen);") != std::string::npos, "plane b args");
  CHECK(kern.find("struct CompPairArgs { uint has0a, srgb0a, has0b, srgb0b, has1, srgb1, dw, dh, sharpen, pad0, pad1, pad2; };") !=
        std::string::npos, "CompPairArgs layout (host: exec_p2_tiled.h XnCompPairArgs)");

  // comp2d_pair_fast: comp2d_pair where xn_p2_pair_fast_ok holds (has0a = has0b = 1, srgb0a = srgb0b = 0,
  // sharpen 2, t0a / t0b the same size != the composite): there comp_pair_plane = float4(comp_upscale_cr(t0, s, uv, 2),
  // 1) on both planes. Every statement of comp_upscale_cr must appear verbatim in comp_cr_taps (positions / weights,
  // a function of the texture size and uv only) or comp_cr_sharpen2 (the taps, the blend and the mode == 2u block);
  // the kernel computes the taps once from t0a (t0b has its size) and feeds both planes, then runs comp2d_pair's UI
  // blend and writes. Identical statements on identical values: bit-identical to comp2d_pair (Metal safe math, as
  // exec_metal.m compiles the library).
  {
    size_t ua = kern.find("static inline float3 comp_upscale_cr(");
    std::string up = ua == std::string::npos ? "" : kern.substr(ua, kern.find("kernel void comp2d(", ua) - ua);
    size_t ta = kern.find("static inline CompCrTaps comp_cr_taps(");
    size_t sa = kern.find("static inline float3 comp_cr_sharpen2(");
    std::string taps = (ta == std::string::npos || sa == std::string::npos || sa < ta) ? "" : kern.substr(ta, sa - ta);
    std::string shp = sa == std::string::npos ? "" : kern.substr(sa, kern.find("kernel void comp2d_pair_fast(", sa) - sa);
    std::string fast = section(kern, "kernel void comp2d_pair_fast(");
    CHECK(!up.empty() && !taps.empty() && !shp.empty() && !fast.empty(), "comp_upscale_cr / comp_cr_taps / comp_cr_sharpen2 / comp2d_pair_fast not found");
    CHECK(kern.find("struct CompCrTaps { float2 tc0, tc12, tc3; half wT, wL, wC, wR, wB; };") != std::string::npos, "CompCrTaps");
    const char *tap_lines[] = {
        "float2 texSize = float2(t.get_width(), t.get_height());",
        "float2 invTex = 1.0f / texSize;",
        "float2 samplePos = uv * texSize;",
        "float2 texPos1 = floor(samplePos - 0.5f) + 0.5f;",
        "float2 f = samplePos - texPos1;",
        "float2 f2 = f * f;",
        "float2 f3 = f2 * f;",
        "float2 w0 = f2 - 0.5f * (f3 + f);",
        "float2 w1 = 1.5f * f3 - 2.5f * f2 + 1.0f;",
        "float2 w3 = 0.5f * (f3 - f2);",
        "float2 w2 = 1.0f - w0 - w1 - w3;",
        "float2 w12 = w1 + w2;",
        "float2 offset12 = w2 / max(w12, float2(1e-5f));",
        "float2 tc0 = (texPos1 - 1.0f) * invTex;",
        "float2 tc12 = (texPos1 + offset12) * invTex;",
        "float2 tc3 = (texPos1 + 2.0f) * invTex;",
        "half wT = half(w12.x * w0.y);",
        "half wL = half(w0.x * w12.y);",
        "half wC = half(w12.x * w12.y);",
        "half wR = half(w3.x * w12.y);",
        "half wB = half(w12.x * w3.y);"};
    for (const char *l : tap_lines) {
      CHECK(up.find(l) != std::string::npos, "comp_upscale_cr drifted: %s", l);
      CHECK(taps.find(l) != std::string::npos, "comp_cr_taps lacks comp_upscale_cr's: %s", l);
    }
    CHECK(taps.find("return CompCrTaps{tc0, tc12, tc3, wT, wL, wC, wR, wB};") != std::string::npos, "comp_cr_taps return");
    CHECK(shp.find("const float2 tc0 = k.tc0, tc12 = k.tc12, tc3 = k.tc3;") != std::string::npos, "comp_cr_sharpen2 positions");
    CHECK(shp.find("const half wT = k.wT, wL = k.wL, wC = k.wC, wR = k.wR, wB = k.wB;") != std::string::npos, "comp_cr_sharpen2 weights");
    const char *shp_lines[] = {
        "half3 cT = half3(t.sample(s, float2(tc12.x, tc0.y)).rgb);",
        "half3 cL = half3(t.sample(s, float2(tc0.x, tc12.y)).rgb);",
        "half3 cC = half3(t.sample(s, float2(tc12.x, tc12.y)).rgb);",
        "half3 cR = half3(t.sample(s, float2(tc3.x, tc12.y)).rgb);",
        "half3 cB = half3(t.sample(s, float2(tc12.x, tc3.y)).rgb);",
        "half3 cr = saturate((cT * wT + cL * wL + cC * wC + cR * wR + cB * wB) / (wT + wL + wC + wR + wB));",
        "half3 lo = min(min(cT, cB), min(cL, cR));",
        "half3 mx = max(max(cT, cB), max(cL, cR));",
        "half3 lo5 = min(lo, cr), mx5 = max(mx, cr);",
        "half3 delta = cr - 0.25h * ((cT + cB) + (cL + cR));",
        "half3 limit = min(lo5 / max(mx5, 0.001h), (1.h - mx5) / max(1.h - lo5, 0.001h));",
        "half lim_s = min(0.75h, min(limit.r, min(limit.g, limit.b)));",
        "half anti_halo = 1.h / (1.h + 4.h * max(abs(delta.g) - 0.08h, 0.h));",
        "half gain = 0.50h * lim_s * anti_halo;",
        "cr = saturate(cr + delta * (gain / (1.h - gain)));",
        "return float3(cr);"};
    for (const char *l : shp_lines) {
      CHECK(up.find(l) != std::string::npos, "comp_upscale_cr drifted: %s", l);
      CHECK(shp.find(l) != std::string::npos, "comp_cr_sharpen2 lacks comp_upscale_cr's: %s", l);
    }
    // The mode == 2u block is the only branch in comp_upscale_cr; comp_cr_sharpen2 has none.
    CHECK(up.find("if (mode == 2u) {") != std::string::npos, "comp_upscale_cr sharpen branch drifted");
    CHECK(shp.find("if (") == std::string::npos && taps.find("if (") == std::string::npos, "fast helpers must not branch");
    // The kernel: comp2d_pair's bindings, prologue, UI blend and writes; the planes through the shared taps.
    const char *fast_lines[] = {
        "kernel void comp2d_pair_fast(constant CompPairArgs &p [[buffer(0)]], texture2d<float, access::sample> t0a [[texture(0)]], "
        "texture2d<float, access::sample> t1 [[texture(1)]], texture2d<float, access::write> dsta [[texture(2)]], "
        "texture2d<float, access::sample> t0b [[texture(3)]], texture2d<float, access::write> dstb [[texture(4)]], "
        "uint2 gid [[thread_position_in_grid]]) {",
        "if (gid.x >= p.dw || gid.y >= p.dh) return;",
        "constexpr sampler s(mag_filter::linear, min_filter::linear, address::clamp_to_edge);",
        "const float2 inv_dim = 1.0f / float2(float(p.dw), float(p.dh));",
        "const float2 uv = (float2(gid) + 0.5f) * inv_dim;",
        "const CompCrTaps k = comp_cr_taps(t0a, uv);",
        "float4 ca = float4(comp_cr_sharpen2(t0a, s, k), 1.0f);",
        "float4 cb = float4(comp_cr_sharpen2(t0b, s, k), 1.0f);",
        "if (p.has1) {",
        "float4 ui = (t1.get_width() == p.dw && t1.get_height() == p.dh) ? t1.read(gid) : t1.sample(s, uv);",
        "if (p.srgb1) ui.rgb = comp_lin_to_srgb(ui.rgb);",
        "ca.rgb = fma(ca.rgb, 1.0f - ui.a, ui.rgb);",
        "cb.rgb = fma(cb.rgb, 1.0f - ui.a, ui.rgb);",
        "dsta.write(float4(ca.rgb, 1.0f), gid);",
        "dstb.write(float4(cb.rgb, 1.0f), gid);"};
    for (const char *l : fast_lines) {
      CHECK(fast.find(l) != std::string::npos, "comp2d_pair_fast lacks: %s", l);
      if (std::strncmp(l, "kernel void", 11) != 0 && std::strncmp(l, "const CompCrTaps", 16) != 0 &&
          std::strncmp(l, "float4 ca = float4(comp_cr", 26) != 0 && std::strncmp(l, "float4 cb = float4(comp_cr", 26) != 0)
        CHECK(pair.find(l) != std::string::npos, "comp2d_pair drifted from comp2d_pair_fast's: %s", l);
    }
    // The decisions the gate fixes are not read from the args.
    for (const char *f : {"p.has0a", "p.has0b", "p.srgb0a", "p.srgb0b", "p.sharpen", "comp_upscale_cr"})
      CHECK(fast.find(f) == std::string::npos, "comp2d_pair_fast reads %s", f);
  }

  // The tiled guard kernels: fg_guard's / fg_guard_comp's statements with prev / curr through the tile views.
  std::string g = section(fg, "kernel void fg_guard("), gt = section(fg, "kernel void fg_guard_tiled(");
  std::string fc = section(fg, "kernel void fg_guard_comp("), fct = section(fg, "kernel void fg_guard_comp_tiled(");
  CHECK(!g.empty() && !gt.empty() && !fc.empty() && !fct.empty(), "FG kernels not found");
  CHECK(g.find("dst.write(float4(fg_guard_px(prev, curr, generated, motion, ga, p), 1.0f), p);") != std::string::npos, "fg_guard drifted");
  CHECK(gt.find("dst.write(float4(fg_guard_px(vp, vc, generated, motion, ga, p), 1.0f), p);") != std::string::npos, "fg_guard_tiled write");
  for (const std::string *k : {&gt, &fct}) {
    CHECK(k->find("threadgroup float sp[972], sc[972];") != std::string::npos, "tile storage");
    CHECK(k->find("const int2 org = int2(tg * 16u) - 1;") != std::string::npos, "tile origin");
    CHECK(k->find("fg_tile_load(prev, sp, org, li, 256u);") != std::string::npos, "prev tile load");
    CHECK(k->find("fg_tile_load(curr, sc, org, li, 256u);") != std::string::npos, "curr tile load");
    CHECK(k->find("threadgroup_barrier(mem_flags::mem_threadgroup);") != std::string::npos, "barrier");
    CHECK(k->find("const FgTile<texture2d<float, access::read>> vp = {prev, sp, org}, vc = {curr, sc, org};") != std::string::npos, "views");
    // The bounds test comes after the barrier: every thread of the group loads.
    CHECK(k->find("threadgroup_barrier") < k->find(" return;"), "early return before the barrier");
  }
  CHECK(gt.find("if (p.x >= dst.get_width() || p.y >= dst.get_height()) return;") != std::string::npos, "fg_guard_tiled bounds");
  const char *comp_lines[] = {
      "if (gid.x >= p.dw || gid.y >= p.dh) return;",
      "constexpr sampler s(mag_filter::linear, min_filter::linear, address::clamp_to_edge);",
      "const float2 inv_dim = 1.0f / float2(float(p.dw), float(p.dh));",
      "const float2 uv = (float2(gid) + 0.5f) * inv_dim;",
      "if (p.has1) {",
      "float4 ui = (t1.get_width() == p.dw && t1.get_height() == p.dh) ? t1.read(gid) : t1.sample(s, uv);",
      "c = p2_ui_over(c, ui, p.srgb1);",
      "dst.write(float4(c, 1.0f), gid);"};
  for (const char *l : comp_lines) {
    CHECK(fc.find(l) != std::string::npos, "fg_guard_comp drifted: %s", l);
    CHECK(fct.find(l) != std::string::npos, "fg_guard_comp_tiled lacks fg_guard_comp's: %s", l);
  }
  CHECK(fc.find("float3 c = p2_store_load(fg_guard_px(prev, curr, generated, motion, p.ga, gid), p.quant);") != std::string::npos, "fg_guard_comp guard");
  CHECK(fct.find("float3 c = p2_store_load(fg_guard_px(vp, vc, generated, motion, p.ga, gid), p.quant);") != std::string::npos, "fg_guard_comp_tiled guard");
}

// host gates
static void test_gates() {
  CHECK(sizeof(XnCompPairArgs) == 48u, "XnCompPairArgs layout");
  // On a Retina display: t0 1920x1080, t1 3840x2160 UI, drawable 3456x1976 -> fused_plane0, sharpen 2: comp2d upscales the scene (1920x1080), so the
  // pass of test_p2_fuse_math does not apply.
  XnP2FuseIn f = {1, 1, 1, 0, 0, 0, 2u, 1920u, 1080u, 3456u, 1976u, 3456u, 1976u, XN_P2_SCENE_UNORM8};
  CHECK(!xn_p2_fuse_ok(&f) && std::strcmp(xn_p2_fuse_why(&f), "scene_ne_comp") == 0, "retina: %s", xn_p2_fuse_why(&f));
  XnP2FuseIn n = {1, 1, 1, 0, 0, 0, 0u, 1920u, 1080u, 1920u, 1080u, 1920u, 1080u, XN_P2_SCENE_UNORM8};
  CHECK(xn_p2_fuse_ok(&n) && std::strcmp(xn_p2_fuse_why(&n), "ok") == 0, "native 1080p fuses");
  XnP2FuseIn t = n; t.enabled = 0; CHECK(std::strcmp(xn_p2_fuse_why(&t), "disabled") == 0, "why disabled");
  t = n; t.have_pipe = 0; CHECK(std::strcmp(xn_p2_fuse_why(&t), "no_pipe") == 0, "why no_pipe");
  t = n; t.have_idst = 0; CHECK(std::strcmp(xn_p2_fuse_why(&t), "no_idst") == 0, "why no_idst");
  t = n; t.title = 1; CHECK(std::strcmp(xn_p2_fuse_why(&t), "title") == 0, "why title");
  t = n; t.spatial = 1; CHECK(std::strcmp(xn_p2_fuse_why(&t), "spatial") == 0, "why spatial");
  t = n; t.mfx_post = 1; CHECK(std::strcmp(xn_p2_fuse_why(&t), "mfx_post") == 0, "why mfx_post");
  t = n; t.sharpen = 1u; CHECK(std::strcmp(xn_p2_fuse_why(&t), "sharpen1") == 0, "why sharpen1");
  t = n; t.idst_w = 3456u; CHECK(std::strcmp(xn_p2_fuse_why(&t), "idst_ne_comp") == 0, "why idst");
  t = n; t.scene_kind = XN_P2_SCENE_OTHER; CHECK(std::strcmp(xn_p2_fuse_why(&t), "scene_fmt") == 0, "why fmt");
  // why == "ok" exactly when the gate fuses, over a sweep of single-field changes.
  for (int k = 0; k < 13; ++k) {
    XnP2FuseIn u = n;
    switch (k) {
      case 0: u.enabled = 0; break; case 1: u.have_pipe = 0; break; case 2: u.have_idst = 0; break;
      case 3: u.title = 1; break; case 4: u.spatial = 1; break; case 5: u.mfx_post = 1; break;
      case 6: u.sharpen = 1u; break; case 7: u.sharpen = 3u; break; case 8: u.scene_w = 0u; u.comp_w = 0u; u.idst_w = 0u; break;
      case 9: u.scene_h = 1081u; break; case 10: u.scene_kind = XN_P2_SCENE_HALF; break;
      case 11: u.idst_h = 1u; break; default: break;
    }
    CHECK((std::strcmp(xn_p2_fuse_why(&u), "ok") == 0) == (xn_p2_fuse_ok(&u) != 0), "why/ok disagree (case %d: %s)", k,
          xn_p2_fuse_why(&u));
  }
  // Pairing: the Retina run pairs (no MetalFX post: fused_plane0 composites straight into the drawable-size targets).
  XnP2PairIn p = {1, 0, 1, 3456u, 1976u, 3456u, 1976u, 3456u, 1976u};
  CHECK(xn_p2_pair_ok(&p), "retina pairs");
  XnP2PairIn q = p; q.have_pipe = 0; CHECK(!xn_p2_pair_ok(&q), "no pipeline");
  q = p; q.mfx_post = 1; CHECK(!xn_p2_pair_ok(&q), "mfx_post");
  q = p; q.same_encoder = 0; CHECK(!xn_p2_pair_ok(&q), "different encoders");
  q = p; q.icomp_w = 3840u; CHECK(!xn_p2_pair_ok(&q), "idst size");
  q = p; q.comp_h = 2160u; CHECK(!xn_p2_pair_ok(&q), "dst size");
  q = p; q.cw = 0u; q.icomp_w = 0u; q.comp_w = 0u; CHECK(!xn_p2_pair_ok(&q), "empty");

  // When comp2d_pair_fast is taken: in that case (guarded and t0 1920x1080, composite 3456x1976, sharpen 2, linear planes, UI 3840x2160 sRGB or not);
  // breaking any condition it is written for refuses it.
  const XnCompPairArgs ra = {1u, 0u, 1u, 0u, 1u, 0u, 3456u, 1976u, 2u, 0u, 0u, 0u};
  XnP2PairFastIn fi = {1, &ra, 1920u, 1080u, 1920u, 1080u};
  CHECK(xn_p2_pair_fast_ok(&fi), "retina takes comp2d_pair_fast");
  XnCompPairArgs ra1 = ra; ra1.srgb1 = 1u; ra1.has1 = 0u;
  XnP2PairFastIn fj = fi; fj.a = &ra1; CHECK(xn_p2_pair_fast_ok(&fj), "UI plane state is runtime (has1 / srgb1)");
  for (int k = 1; k < 13; ++k) {
    XnCompPairArgs b = ra;
    XnP2PairFastIn g = fi;
    g.a = &b;
    switch (k) {
      case 1: g.have_pipe = 0; break;
      case 2: b.has0a = 0u; break;
      case 3: b.has0b = 0u; break;                  // no src0
      case 4: b.srgb0a = 1u; break;
      case 5: b.srgb0b = 1u; break;
      case 6: b.sharpen = 3u; break;                // fused_plane0 title / float / non-RGBA8Unorm
      case 7: b.sharpen = 0u; break;
      case 8: g.t0b_w = 1921u; break;               // the taps are per size
      case 9: g.t0b_h = 1079u; break;
      case 10: g.t0a_w = 3456u; g.t0a_h = 1976u; g.t0b_w = 3456u; g.t0b_h = 1976u; break;   // same size: read, not CR
      case 11: g.t0a_w = 0u; g.t0b_w = 0u; break;
      default: g.a = nullptr; break;
    }
    CHECK(!xn_p2_pair_fast_ok(&g), "comp2d_pair_fast gate case %d must refuse", k);
  }
  // Only one of the two dimensions equal to the composite: still upscaled (comp_upscale_cr) in comp2d_pair.
  XnP2PairFastIn fw = fi; fw.t0a_w = 3456u; fw.t0b_w = 3456u; CHECK(xn_p2_pair_fast_ok(&fw), "width-only match upscales");
  CHECK(xn_p2_pair_fast_tg(1024u) == 16u && xn_p2_pair_fast_tg(256u) == 16u && xn_p2_pair_fast_tg(255u) == 8u, "comp2d_pair_fast threadgroup edge");

  // Without C2 (flags & 2 == 0) and with fg_out in UNORM8, whose 256 levels are all finite, fg_guard_px returns its RGB bit
  // for bit, so fg_guard and its barrier can be left out and fg_out bound itself.
  const XnP2SkipGuardIn sg_ok = {1, 1, 0, 0, 0, 0};
  CHECK(xn_p2_skip_guard_ok(&sg_ok), "UNORM8 + C2 off + same_fmt skips identity fg_guard");
  CHECK(!xn_p2_skip_guard_ok(nullptr), "NULL rejected");
  for (int k = 2; k < 8; ++k) {
    XnP2SkipGuardIn b = sg_ok;
    switch (k) {
      case 2: b.is_unorm8 = 0; break;
      case 3: b.same_fmt = 0; break;
      case 4: b.title = 1; break;
      case 5: b.spatial = 1; break;
      case 6: b.check = 1; break;
      default: b.dump = 1; break;
    }
    CHECK(!xn_p2_skip_guard_ok(&b), "xn_p2_skip_guard_ok case %d must refuse", k);
  }
  {
    ShimTex prev(256, 1, float4(NAN, INFINITY, -INFINITY, 1.0f));
    ShimTex curr(256, 1, float4(NAN, INFINITY, -INFINITY, 1.0f));
    ShimTex gen(256, 1, float4()), mot(1, 1, float4());
    for (uint x = 0; x < 256u; ++x) {
      float f = (float)x / 255.0f;
      gen.at(x, 0) = float4(f, (float)((x * 37u) & 255u) / 255.0f, (float)(255u - x) / 255.0f, 0.25f);
    }
    FgGuardArgs ga = {float2(1.0f, 1.0f), 0u, 0u};
    for (uint x = 0; x < 256u; ++x) {
      float3 out = fg_guard_px(prev, curr, gen, mot, ga, uint2(x, 0));
      float4 src = gen.at(x, 0);
      CHECK(same3(out, float3(src.x, src.y, src.z)), "UNORM8 identity failed at %u", x);
    }
  }

  // fused_plane0 does not need t1.width >= dw: a 1080p UI, or none, uses it too.
  CHECK(xn_p2_fused_plane0_ok(1, 1, 1920u, 1080u, 3456u, 1976u),
        "1080p t0 -> Retina dw uses fused_plane0 regardless of t1 size");
  CHECK(xn_p2_fused_plane0_ok(1, 1, 1600u, 900u, 1920u, 1080u),
        "1600x900 t0 -> 1080p dw uses fused_plane0");
  CHECK(!xn_p2_fused_plane0_ok(1, 1, 1280u, 720u, 3456u, 1976u),
        "t0 < 1600 wide stays on spatial scaler");
  CHECK(!xn_p2_fused_plane0_ok(1, 1, 3456u, 1976u, 3456u, 1976u),
        "same-size t0 == dw needs no upscale");
  CHECK(!xn_p2_fused_plane0_ok(1, 1, 3840u, 2160u, 3456u, 1976u),
        "downscale t0 > dw is not fused_plane0");
  CHECK(!xn_p2_fused_plane0_ok(0, 1, 1920u, 1080u, 3456u, 1976u),
        "mfx_present=0 disables fused_plane0");
  CHECK(!xn_p2_fused_plane0_ok(1, 0, 1920u, 1080u, 3456u, 1976u),
        "missing t0 disables fused_plane0");
}

int main() {
  std::printf("test_p2_tiled_math\n");
  test_text_guard();
  test_gates();
  test_tile_view();
  test_tiled_guard();
  std::printf("%s: %lld checks, %d failures\n", g_fail ? "FAIL" : "PASS", g_checks, g_fail);
  return g_fail ? 1 : 0;
}
