// The guard behind frame generation (src/exec/exec_fg_guard_core.h, which the fg_guard kernel compiles too) and its scale and flag maths
// (src/exec/exec_fg_math.h), on the CPU. XNATIVE_FG_GUARD=0 (flags 0, the default) passes MetalFX's picture through and only repairs NaN, without
// reading prev, curr or motion for finite pixels; flags 2 clips against both real frames (C2); flags 10 also keeps what is found in both along the
// motion. --neg: broken variants of pass-through, NaN repair, clipping and keep must all be caught.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include "fg_msl_shim.h"
#include "exec_fg_math.h"

using namespace msl;

static int g_fail = 0, g_checks = 0, g_quiet = 0;
static int g_mut = 0;  // 0 = production; 1..4 = --neg mutants
#define CHECK(cond, ...) do { ++g_checks; if (!(cond)) { ++g_fail; if (!g_quiet) { \
  std::printf("FAIL %s:%d: ", __FILE__, __LINE__); std::printf(__VA_ARGS__); std::printf("\n"); } } } while (0)

// Output 240x135 with a 140x78 guide: the live 1920x1080 / 1120x624 ratio (1.714, 1.731).
enum { W = 240, H = 135, MW = 140, MH = 78 };
static const float RX = (float)W / MW, RY = (float)H / MH;
static const float4 kSky(0.70f, 0.75f, 0.80f, 1.0f), kWire(0.05f, 0.05f, 0.06f, 1.0f);
static const float4 kSign(0.90f, 0.80f, 0.10f, 1.0f), kInk(0.08f, 0.08f, 0.08f, 1.0f);
static const float4 kRoad(0.22f, 0.22f, 0.23f, 1.0f), kPhone(0.95f, 0.95f, 0.97f, 1.0f);

// The shim passes textures by value: hand the guard a pointer view so a call does not copy whole images.
struct View {
  const ShimTex *t;
  long long *reads = nullptr;
  uint get_width() const { return t->w; }
  uint get_height() const { return t->h; }
  float4 read(uint2 p) const {
    if (reads) ++(*reads);
    return t->read(p);
  }
};

static float3 run_guard_m(View a, View b, View g, View m, FgGuardArgs ga, uint2 p) {
  if (g_mut == 1 && (ga.flags & 2u) == 0u) {
    // Broken: force C2 clamp even when XNATIVE_FG_GUARD=0.
    ga.flags |= 2u;
  } else if (g_mut == 2 && (ga.flags & 2u) == 0u) {
    // Broken: skip NaN repair on flags=0.
    return fg_c3(g.read(p));
  } else if (g_mut == 3 && (ga.flags & 2u) != 0u) {
    // Broken: disable C2 clamp.
    ga.flags &= ~2u;
  } else if (g_mut == 4 && (ga.flags & 8u) != 0u) {
    // Broken: disable bit-3 motion-compensated keep.
    ga.flags &= ~8u;
  }
  return fg_guard_px(a, b, g, m, ga, p);
}

static float hash01(int x, int y) {
  uint32_t h = (uint32_t)x * 374761393u + (uint32_t)y * 668265263u;
  h = (h ^ (h >> 13)) * 1274126177u;
  return (float)((h ^ (h >> 16)) & 0xffffu) / 65535.0f;
}
// Asphalt: per-pixel grain plus 3 px blotches (the frequency mix of an upscaled frame).
static float4 asphalt(float x, float y) {
  int ix = (int)std::floor(x), iy = (int)std::floor(y);
  float g = 0.20f + 0.05f * hash01(ix, iy) + 0.06f * hash01(ix / 3, iy / 3 + 9999);
  return float4(g, g * 0.98f, g * 0.95f, 1.0f);
}

struct Scene {
  ShimTex prev, curr, gen, motion;
  explicit Scene(float4 bg) : prev(W, H, bg), curr(W, H, bg), gen(W, H, bg), motion(MW, MH, float4(0, 0, 0, 0)) {}
  // img(t, x, y) at pixel centres for t = 0 / 0.5 / 1; mv_out(x, y) = guide motion (prev - cur, OUTPUT px) of the
  // current frame at output position (x, y), sampled at guide texel centres and stored in render px (FFX scale 1).
  void build(const std::function<float4(float, float, float)> &img, const std::function<float2(float, float)> &mv_out) {
    for (int y = 0; y < H; ++y)
      for (int x = 0; x < W; ++x) {
        prev.at(x, y) = img(0.0f, x + 0.5f, y + 0.5f);
        curr.at(x, y) = img(1.0f, x + 0.5f, y + 0.5f);
        gen.at(x, y) = img(0.5f, x + 0.5f, y + 0.5f);
      }
    for (int gy = 0; gy < MH; ++gy)
      for (int gx = 0; gx < MW; ++gx) {
        float2 m = mv_out((gx + 0.5f) * RX, (gy + 0.5f) * RY);
        motion.at(gx, gy) = float4(m.x / RX, m.y / RY, 0, 0);
      }
  }
  float3 run(uint x, uint y, uint flags) const {
    FgGuardArgs ga;
    ga.mv_to_out = float2(RX, RY);
    ga.flags = flags;
    ga.pad = 0;
    View a{&prev}, b{&curr}, g{&gen}, m{&motion};
    return run_guard_m(a, b, g, m, ga, uint2(x, y));
  }
  // Pixels changed by more than 2/255 against `ideal` over a rectangle, and the mean |error|.
  int changed(uint flags, int x0, int y0, int x1, int y1, const ShimTex &ideal, double *mean_err) const {
    int n = 0;
    double sum = 0.0;
    for (int y = y0; y < y1; ++y)
      for (int x = x0; x < x1; ++x) {
        float4 i = ideal.read(uint2(x, y));
        float d = fg_maxabs(run(x, y, flags) - float3(i.x, i.y, i.z));
        n += d > 2.0f / 255.0f;
        sum += d;
      }
    if (mean_err) *mean_err = sum / ((double)(x1 - x0) * (y1 - y0));
    return n;
  }
};
static float luma(float3 c) { return fg_luma(c); }
static float dist(float3 a, float4 b) { return fg_maxabs(a - float3(b.x, b.y, b.z)); }

// 0) The default (flags 0): finite generated pixels pass through bit for bit, with no read of prev, curr or motion.
static void test_default_flags0_fast_path() {
  Scene s(kRoad);
  for (int y = 0; y < H; ++y)
    for (int x = 0; x < W; ++x)
      s.gen.at(x, y) = float4((x % 17) / 16.0f, (y % 19) / 18.0f, 0.5f, 1.0f);
  long long prev_reads = 0, curr_reads = 0, gen_reads = 0, mot_reads = 0;
  View a{&s.prev, &prev_reads}, b{&s.curr, &curr_reads}, g{&s.gen, &gen_reads}, m{&s.motion, &mot_reads};
  FgGuardArgs ga;
  ga.mv_to_out = float2(RX, RY);
  ga.flags = 0u;
  ga.pad = 0;
  int diff = 0;
  for (uint y = 0; y < H; ++y)
    for (uint x = 0; x < W; ++x) {
      float3 o = run_guard_m(a, b, g, m, ga, uint2(x, y));
      float4 e = s.gen.read(uint2(x, y));
      float3 e3(e.x, e.y, e.z);
      diff += std::memcmp(&o, &e3, sizeof o) != 0;
    }
  CHECK(diff == 0, "flags 0 must return finite generated pixels bit-exact (%d diffs)", diff);
  CHECK(prev_reads == 0 && curr_reads == 0 && mot_reads == 0,
        "flags 0 must not read prev/curr/motion on finite pixels (reads=%lld/%lld/%lld)",
        prev_reads, curr_reads, mot_reads);
  CHECK(gen_reads == (long long)W * H, "flags 0 must read generated once per pixel (%lld vs %d)", gen_reads, W * H);
}

// 1) Fast driving: a textured road flows down and out at the bottom edge, D(y) px a real frame, more toward the bottom (about 230 px at the bottom of
// 1080 rows; here 58 px at 135 rows), with an ideal interpolation. Unused bits (15) behave as 10: no band. A change of 3/255 in one pixel is counted
// with flags 0.
static void test_fast_road_identity() {
  for (float Dmax : {16.0f, 58.0f}) {
    Scene s(kRoad);
    auto D = [&](float y) { return Dmax * (0.25f + 0.75f * y / H); };
    auto src = [&](float t, float y) { float y0 = y; for (int k = 0; k < 40; ++k) y0 = y - t * D(y0); return y0; };
    s.build([&](float t, float x, float y) { return asphalt(x, src(t, y)); },
            [&](float, float y) { return float2(0.0f, src(1.0f, y) - y); });
    ShimTex ideal = s.gen;
    for (uint f : {0u, 2u, 10u, 15u}) {
      double e = 0.0;
      int n = s.changed(f, 0, 0, W, H, ideal, &e);
      if (!g_quiet)
        std::printf("  fast road D<=%g: flags %2u changes %d/%d correct pixels (mean %.6f)\n", Dmax, f, n, W * H, e);
      if (f == 0u) CHECK(n == 0, "flags 0 changed %d correct pixels", n);
      else CHECK(n * 1000 <= W * H && e < 1e-4, "flags %u changed %d correct pixels of a fast road (D<=%g, mean %g)", f, n, Dmax, e);
    }
    s.gen.at(W / 2, H - 3) = float4(ideal.read(uint2(W / 2, H - 3)).x + 3.0f / 255.0f, 0.2f, 0.2f, 1.0f);
    CHECK(s.changed(0u, 0, 0, W, H, ideal, nullptr) == 1, "checker control: one perturbed pixel must be counted");
  }
}

// 2) A palm trunk (14 px, dark bark) moving right over a static sky. D = 8: C2 keeps it; D = 30: flags 0 keeps it, C2 clips it (the known price of
// C2).
static void test_trunk() {
  for (float D : {8.0f, 30.0f}) {
    Scene s(kSky);
    const float x0 = 100.0f, wd = 14.0f;
    auto in = [&](float t, float x, float y) { float l = x0 + t * D; return x >= l && x < l + wd && y > 10 && y < 125; };
    s.build([&](float t, float x, float y) {
              return in(t, x, y) ? float4(0.12f + 0.06f * hash01((int)(x - x0 - t * D), (int)y), 0.10f, 0.08f, 1) : kSky;
            },
            [&](float x, float y) { return in(1.0f, x, y) ? float2(-D, 0.0f) : float2(0.0f); });
    ShimTex ideal = s.gen;
    int n0 = s.changed(0u, 0, 0, W, H, ideal, nullptr), n10 = s.changed(10u, 0, 0, W, H, ideal, nullptr);
    if (!g_quiet)
      std::printf("  trunk D=%g px: flags 0 changes %d, flags 10 changes %d pixels\n", D, n0, n10);
    CHECK(n0 == 0, "flags 0 must not touch the trunk");
    if (D < wd) CHECK(n10 == 0, "C2 must keep a trunk that moved less than its width (changed %d)", n10);
    else CHECK(n10 > 0, "C2's documented cost moved: a trunk faster than its width is no longer clipped");
  }
}

// 3) Ink on a sign (a 4x4 blob) moves 12 px down with the sign; the guide motion is the sign's. C2 alone wears it away; the keep along the motion
// (bit 3) finds it in both real frames.
static void test_moving_surface(float sign) {
  Scene s(kSign);
  for (int gy = 0; gy < MH; ++gy)
    for (int gx = 0; gx < MW; ++gx) s.motion.at(gx, gy) = float4(0.0f, -12.0f * sign / RY, 0, 0);
  auto blob = [&](ShimTex &t, int y0) { for (int y = y0; y < y0 + 4; ++y) for (int x = 60; x < 64; ++x) t.at(x, y) = kInk; };
  blob(s.prev, 40); blob(s.curr, 52); blob(s.gen, 46);
  int c2 = 0, mc = 0;
  for (int y = 46; y < 50; ++y)
    for (int x = 60; x < 64; ++x) {
      c2 += luma(s.run(x, y, 2)) < 0.3f;
      mc += luma(s.run(x, y, 10)) < 0.3f;
    }
  if (!g_quiet)
    std::printf("  moving sign ink (mv sign %+g): C2 keeps %d/16, C2 + motion-compensated keep %d/16\n", sign, c2, mc);
  if (sign > 0) {
    CHECK(c2 < 16, "static C2 should erode ink that moved 12 px (kept %d)", c2);
    CHECK(mc == 16, "bit 3 must keep ink that moves with its surface (kept %d/16)", mc);
  } else {
    CHECK(mc == c2, "a reversed motion sign must not keep anything extra (mc %d, c2 %d)", mc, c2);
  }
}

// 4) C2: an invented bright block (a copy of a phone) over a road, static and moving 10 px up.
static void test_phone_copy(float road_mv) {
  Scene s(kRoad);
  for (int gy = 0; gy < MH; ++gy)
    for (int gx = 0; gx < MW; ++gx) s.motion.at(gx, gy) = float4(0.0f, road_mv / RY, 0, 0);
  for (int y = 50; y < 70; ++y) for (int x = 60; x < 90; ++x) s.gen.at(x, y) = kPhone;
  for (uint f : {2u, 10u}) {
    float worst = 0.0f;
    for (int y = 50; y < 70; ++y)
      for (int x = 60; x < 90; ++x) worst = std::fmax(worst, dist(s.run(x, y, f), kRoad));
    if (!g_quiet)
      std::printf("  phone copy over road (mv %g) flags %u: worst residue %.4f\n", road_mv, f, worst);
    CHECK(worst <= 0.0401f, "the phone copy must stay clipped (flags %u residue %.4f)", f, worst);
  }
}

// 5) C2: a copy of a bumper dragged over road that was hidden before.
static void test_bumper_copy() {
  Scene s(kRoad);
  const float D = 40.0f;
  auto car = [&](float x, float y) { return x >= 90 && x < 150 && y >= 60 && y < 85; };
  s.build([&](float t, float x, float y) {
            if (car(x, y)) return y >= 80 ? float4(0.05f, 0.05f, 0.06f, 1) : float4(0.75f, 0.72f, 0.68f, 1);
            return asphalt(x, y - t * D);
          },
          [&](float x, float y) { return car(x, y) ? float2(0.0f) : float2(0.0f, -D); });
  ShimTex ideal = s.gen;
  for (int y = 90; y < 95; ++y) for (int x = 90; x < 150; ++x) s.gen.at(x, y) = float4(0.05f, 0.05f, 0.06f, 1);
  double raw = 0.0, c2 = 0.0, mc = 0.0;
  s.changed(0u, 90, 90, 150, 95, ideal, &raw);
  s.changed(2u, 90, 90, 150, 95, ideal, &c2);
  s.changed(10u, 90, 90, 150, 95, ideal, &mc);
  if (!g_quiet)
    std::printf("  bumper copy below the car: mean error raw %.4f, C2 %.4f, C2 + mc %.4f\n", raw, c2, mc);
  CHECK(c2 < 0.5 * raw && mc < 0.5 * raw, "C2 must remove most of a dragged bumper copy (%.4f %.4f vs %.4f)", c2, mc, raw);
}

// 6) C2: debris on a static sky is clipped; flags 0 passes it unchanged.
static void test_sky_debris() {
  Scene s(kSky);
  for (int x = 10; x < W - 10; x += 13) s.gen.at(x, 20) = kWire;
  for (int x = 10; x < W - 10; ++x) if ((x / 3) % 3 == 0) s.gen.at(x, 60) = kWire;
  float worst_c2 = 0.0f, worst_mc = 0.0f;
  int kept_raw = 0;
  for (int y : {20, 60})
    for (int x = 0; x < W; ++x) {
      worst_c2 = std::fmax(worst_c2, dist(s.run(x, y, 2), kSky));
      worst_mc = std::fmax(worst_mc, dist(s.run(x, y, 10), kSky));
      kept_raw += luma(s.run(x, y, 0)) < 0.3f;
    }
  if (!g_quiet)
    std::printf("  sky specks + dashed fragments: worst residue C2 %.4f, C2 + mc %.4f; flags 0 keeps %d debris pixels\n",
                worst_c2, worst_mc, kept_raw);
  CHECK(worst_c2 <= 0.0401f && worst_mc <= 0.0401f, "sky debris must be clipped (%.4f %.4f)", worst_c2, worst_mc);
  CHECK(kept_raw > 0, "flags 0 is the raw interpolator: debris passes");
}

// 7) Static textured content, every flag value 0..15 (retired bits included): returned bit-exact.
static void test_static_identity() {
  Scene s(kSky);
  for (int y = 0; y < H; ++y)
    for (int x = 0; x < W; ++x) {
      float4 c((x * 7 % 13) / 13.0f, (y * 5 % 11) / 11.0f, ((x + y) % 7) / 7.0f, 1.0f);
      s.prev.at(x, y) = s.curr.at(x, y) = s.gen.at(x, y) = c;
    }
  int bad = 0;
  for (uint f = 0; f < 16u; ++f)
    for (int y = 0; y < H; y += 3)
      for (int x = 0; x < W; x += 3) bad += dist(s.run(x, y, f), s.gen.at(x, y)) != 0.0f;
  CHECK(bad == 0, "static identity changed %d pixels", bad);
}

// 8) Retired bits 0 and 2 (the exit band) are ignored: flags f and f | 5 agree bit for bit.
static void test_retired_bits() {
  Scene s(kRoad);
  s.build([&](float t, float x, float y) { return asphalt(x, y - t * 40.0f); },
          [&](float, float) { return float2(0.0f, -40.0f); });
  for (int y = H - 15; y < H - 5; ++y) for (int x = 40; x < 80; ++x) s.gen.at(x, y) = kPhone;
  int diff = 0;
  for (uint f : {0u, 2u, 8u, 10u})
    for (int y = 0; y < H; ++y)
      for (int x = 0; x < W; ++x) {
        float3 a = s.run(x, y, f), b = s.run(x, y, f | 5u);
        diff += std::memcmp(&a, &b, sizeof a) != 0;
      }
  CHECK(diff == 0, "retired exit-band bits changed %d pixels", diff);
}

// 9) Non-finite interpolator values are replaced by curr, else prev, else 0, with every flag value.
static void test_nan_repair() {
  Scene s(kRoad);
  s.gen.at(5, 5) = float4(NAN, 0, 0, 1);
  s.curr.at(5, 5) = float4(0.3f, 0.3f, 0.3f, 1);
  s.gen.at(6, 5) = float4(INFINITY, 0, 0, 1);
  s.curr.at(6, 5) = float4(NAN, 0, 0, 1);
  s.prev.at(6, 5) = float4(0.4f, 0.4f, 0.4f, 1);
  for (uint f : {0u, 2u, 10u}) {
    float3 a = s.run(5, 5, f), b = s.run(6, 5, f);
    CHECK(std::isfinite(a.x) && std::isfinite(b.x), "flags %u left a non-finite value", f);
    if (f == 0u) CHECK(a.x == 0.3f && b.x == 0.4f, "NaN repair order (curr, then prev): %g %g", a.x, b.x);
  }
}

static void test_host_math() {
  // Live play: FFX mv_scale (1, 1), guide 1120x624, scene 1920x1080.
  const float ffx[2] = {1.0f, 1.0f};
  float fi[2], g[2];
  xn_fg_fi_mv_scale(ffx, fi);
  CHECK(fi[0] == 1.0f && fi[1] == 1.0f, "interpolator scale must stay in render pixels (%g, %g)", fi[0], fi[1]);
  xn_fg_mv_to_out(ffx, 1920, 1080, 1120, 624, g);
  CHECK(std::fabs(g[0] - 1920.0f / 1120.0f) < 1e-6f && std::fabs(g[1] - 1080.0f / 624.0f) < 1e-6f,
        "mv_to_out (%g, %g)", g[0], g[1]);
  const float neg[2] = {-2.0f, 0.5f};
  xn_fg_mv_to_out(neg, 1920, 1080, 960, 540, g);
  CHECK(g[0] == -4.0f && g[1] == 1.0f, "signed scale (%g, %g)", g[0], g[1]);
  xn_fg_mv_to_out(ffx, 1920, 1080, 0, 0, g);
  CHECK(g[0] == 0.0f && g[1] == 0.0f, "no motion texture");
  CHECK(sizeof(FgGuardArgs) == 16u, "FgGuardArgs layout must remain 16 bytes");
}

// FSR 4 takes the guides and then refuses, Apple's comes to the same place: one picture, one set of guides, one reset for the change.
static void test_guides_once() {
  uint64_t taken = 0;
  CHECK(xn_fg_guides_first(&taken, 1) == 1, "the first upscale takes its guides");
  CHECK(xn_fg_guides_first(&taken, 1) == 0, "the same upscale does not take them twice");
  CHECK(xn_fg_guides_first(&taken, 1) == 0, "nor a third time");
  CHECK(xn_fg_guides_first(&taken, 2) == 1, "the next upscale takes its own");
  CHECK(xn_fg_guides_first(&taken, 4) == 1, "a number may be left out");
  // Pictures in a row as scale_fx plays them: what FSR 4 does (1 makes it, 0 refuses), whether the game asks for a reset, and whether the history begins anew.
  static const struct { int fsr4, title, want; } p[] = {
      {1, 0, 1}, {1, 0, 0}, {1, 1, 1}, {1, 0, 0},              // the first ever, then as always; a cut of the game
      {0, 0, 1}, {0, 0, 0}, {0, 0, 0}, {0, 1, 1}, {0, 0, 0},   // refused: once for the change, not each time; a real cut still counts
      {1, 0, 1}, {1, 0, 0}, {0, 1, 1}, {0, 0, 0}};             // back again: once
  int used = 0, stood = 0;
  uint64_t no = 0, for_no = 0, taken_n = 0;
  for (const auto &q : p) {
    ++no;
    int want = 0;
    if (xn_fg_guides_first(&for_no, no)) { ++taken_n; want = xn_fg_guides_reset(q.title, !used || q.title, stood); }
    if (!q.fsr4 && xn_fg_guides_first(&for_no, no)) { ++taken_n; want = 1; }
    if (xn_fg_change_resets(stood, !q.fsr4)) { stood = !q.fsr4; want = 1; }
    used = q.fsr4;
    CHECK(want == q.want, "the history begins anew exactly when it should");
  }
  CHECK(taken_n == sizeof p / sizeof p[0], "one set of guides for each picture");
}

static void test_net_size() {
  const uint32_t red[4] = {1920, 1080, 0, 0}, anr[4] = {1920, 1080, 1120, 624};
  CHECK(xn_fg_net_fits(red, 1920, 1080, 1120, 624) == 1, "the size it was made for");
  CHECK(xn_fg_net_fits(red, 1920, 1080, 1280, 720) == 1, "Redstone takes any depth and motion");
  CHECK(xn_fg_net_fits(red, 2560, 1440, 1120, 624) == 0, "another picture size");
  CHECK(xn_fg_net_fits(red, 1920, 1088, 1120, 624) == 0, "another height alone");
  CHECK(xn_fg_net_fits(anr, 1920, 1080, 1120, 624) == 1, "ANR, all four");
  CHECK(xn_fg_net_fits(anr, 1920, 1080, 1280, 624) == 0, "ANR, another drawn width");
  CHECK(xn_fg_net_fits(anr, 1920, 1080, 1120, 720) == 0, "ANR, another drawn height");
}

static void test_old_interpolator() {
  CHECK(xn_fg_old_done(7, 7, 3, 3) == 1, "both ended");
  CHECK(xn_fg_old_done(7, 6, 3, 3) == 0, "the ticket still runs");
  CHECK(xn_fg_old_done(7, 7, 3, 2) == 0, "the present still runs");
  CHECK(xn_fg_old_done(7, 9, 0, 0) == 1, "there was no present on its own queue");
}

static void run_suite() {
  test_old_interpolator();
  test_net_size();
  test_guides_once();
  test_host_math();
  test_default_flags0_fast_path();
  test_fast_road_identity();
  test_trunk();
  test_moving_surface(1.0f);
  test_moving_surface(-1.0f);
  test_phone_copy(0.0f);
  test_phone_copy(-10.0f);
  test_bumper_copy();
  test_sky_debris();
  test_static_identity();
  test_retired_bits();
  test_nan_repair();
}

int main(int argc, char **argv) {
  if (argc > 1 && std::strcmp(argv[1], "--neg") == 0) {
    static const char *const names[] = {
        "", "force C2 on flags=0", "skip NaN repair on flags=0", "disable C2 clamp", "disable bit-3 MC keep"
    };
    const int n_mut = 4;
    int caught = 0;
    g_quiet = 1;
    for (int m = 1; m <= n_mut; ++m) {
      g_mut = m;
      g_fail = 0;
      g_checks = 0;
      run_suite();
      if (g_fail > 0) {
        ++caught;
        std::printf("  mut %d (%s): caught (%d failures)\n", m, names[m], g_fail);
      } else {
        std::printf("  mut %d (%s): MISSED (0 failures)\n", m, names[m]);
      }
    }
    std::printf("test_fg_guard --neg: %s %d/%d mutants caught\n",
                caught == n_mut ? "ALL" : "ONLY", caught, n_mut);
    return caught == n_mut ? 1 : 0;
  }
  run_suite();
  std::printf("test_fg_guard: %d checks, %d failures\n", g_checks, g_fail);
  return g_fail ? 1 : 0;
}
