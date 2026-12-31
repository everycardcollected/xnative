// Typed buffer formats in the DXIL (MSC) backend, CPU only. test_typed_fmt_dxil [--neg]: a model of every GFX10 buffer format (0..127) as the DXIL
// backend lowers it, against formats.metal written in C. --corpus WORKLIST [--neg]: also real shaders (MTBUF sites patched to other formats through
// gpuc2EmitDxilEx and MSC 4.0.4, the vehicle meshes, the field extraction in AIR). --corpus WORKLIST --stages OUT [--msc]: one line per unique stage:
// the DXIL's sha256 (MSC skipped through gpuc2DxilBlobTap unless --msc) and every typed buffer site the emitter lowered (gpuc2DxilTypedTap). --diff
// BASE NEW: the stages whose DXIL differs between two --stages runs must be exactly those with a site of an extended format (scaled, packed, no
// element, or a missing w). --census WORKLIST: the tbuffer_* / buffer_*_format instructions and MTBUF formats that can be reached. Stages are listed
// as in tests/shaders/shader_gate.c (PS / CS pass 1, VS / MS pass 2 with the PS's reflected attribute masks) with the settings of play:
// XNATIVE_GPUC2=1, native bind, MSC for CS / PS / MS (VS too, for coverage), an XNATIVE_CACHE_DIR of its own. --neg: planted wrong expectations must
// each fail; prints "typed_fmt_dxil --neg: all n/n wrong expectations failed" and exits 1. Exit: 0 pass, 1 fail (--neg: 1 when every plant was
// caught), 2 usage / IO.
#include "gpu.h"
#include "shader.h"
#include "decode.h"
#include "compile/gpuc.h"
#include "backend/dxil_abi.h"
#include "backend/dxil_emit.h"
#include "backend/dxil_fmt.h"
#include <CommonCrypto/CommonDigest.h>
#include <math.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern void shaderBuildGpuOptions(const ShaderCompileOpts *opts, gpuOptions *gopt);
extern gpuErr gpuCompileMscOnly(const gpuProgram *p, const gpuOptions *o, gpuResult *r);

// checks / plants
enum {
  P_NONE,
  P_FMT50_RAW,        // expect format 50 as a raw dword in x, 0 in y..w
  P_SWAP_8_9,         // expect 10_10_10_2 (44-49) with the 2_10_10_10 field layout
  P_W_DEFAULT_ZERO,   // expect w = 0 for a 3-channel format read as xyzw
  P_FMT78_ACCEPTED,   // expect format 78 to compile
  P_FMT0_RAW,         // expect format 0 to read a raw dword
  P_SMALL_NO_DENORM,  // expect 11-bit float denormals flushed to 0
  P_SSCALED_AS_UINT,  // expect SSCALED to read as unsigned
  P_NO_AIR_FIELDS,    // expect no 10-bit field extraction in 7bf0cb2d's AIR
  P_DIFF_EXTRA,       // expect one more changed stage than the diff finds
  P_N
};
static int g_plant, g_fail, g_checks, g_quiet;

static void check(int ok, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void check(int ok, const char *fmt, ...) {
  g_checks++;
  if (ok) return;
  g_fail++;
  if (g_quiet) return;
  va_list a;
  va_start(a, fmt);
  fprintf(stderr, "FAIL ");
  vfprintf(stderr, fmt, a);
  fprintf(stderr, "\n");
  va_end(a);
}

// formats.metal, transliterated (the reference)
static float f_of(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }
static uint32_t u_of(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static void ref_format(uint32_t f, uint32_t out[2]) {
  if (f == 0u || f > 77u || (f >= 30u && f < 36u) || (f >= 37u && f < 43u) || f == 46u || f == 47u) { out[0] = out[1] = 0; return; }
  if (f < 7u) { out[0] = 1; out[1] = f - 1; } else if (f < 14u) { out[0] = 2; out[1] = f - 7; }
  else if (f < 20u) { out[0] = 3; out[1] = f - 14; } else if (f < 23u) { out[0] = 4; out[1] = f - 16; }
  else if (f < 30u) { out[0] = 5; out[1] = f - 23; } else if (f < 37u) { out[0] = 6; out[1] = f - 30; }
  else if (f < 44u) { out[0] = 7; out[1] = f - 37; } else if (f < 50u) { out[0] = 8; out[1] = f - 44; }
  else if (f < 56u) { out[0] = 9; out[1] = f - 50; } else if (f < 62u) { out[0] = 10; out[1] = f - 56; }
  else if (f < 65u) { out[0] = 11; out[1] = f - 58; } else if (f < 72u) { out[0] = 12; out[1] = f - 65; }
  else if (f < 75u) { out[0] = 13; out[1] = f - 68; } else { out[0] = 14; out[1] = f - 71; }
}
static uint32_t ref_bytes(uint32_t l) { return l == 0u ? 0u : l == 1u ? 1u : l < 4u ? 2u : l < 11u ? 4u : l < 13u ? 8u : l == 13u ? 12u : 16u; }
static void ref_bits(uint32_t l, uint32_t b[4]) {
  static const uint8_t t[15][4] = {{0}, {8}, {16}, {8, 8}, {32}, {16, 16}, {11, 11, 10}, {10, 11, 11}, {2, 10, 10, 10},
                                   {10, 10, 10, 2}, {8, 8, 8, 8}, {32, 32}, {16, 16, 16, 16}, {32, 32, 32}, {32, 32, 32, 32}};
  for (int k = 0; k < 4; k++) b[k] = l < 15u ? t[l][k] : 0u;
}
static uint32_t ref_h2f(uint32_t h) { _Float16 x; uint16_t u = (uint16_t)h; memcpy(&x, &u, 2); return u_of((float)x); }
static float ref_ratio(float x, float d) { float r = 1.0f / d, q = x * r; return fmaf(fmaf(-q, d, x), r, q); }
static float ref_small(uint32_t v, uint32_t bits) {
  uint32_t m = bits - 5u, e = v >> m, f = v & ((1u << m) - 1u);
  return e == 31u ? f_of(0x7f800000u | f << (23u - m)) : e ? f_of((e + 112u) << 23 | f << (23u - m)) : (float)f * f_of((127u - 14u - m) << 23);
}
static uint32_t ref_decode1(uint32_t v, uint32_t bits, uint32_t num) {
  if (!bits) return 0u;
  uint32_t top = bits >= 32u ? ~0u : (1u << bits) - 1u;
  int32_t s = (int32_t)(v << ((32u - bits) & 31u)) >> ((32u - bits) & 31u);
  switch (num) {
  case 0: return u_of(ref_ratio((float)v, (float)top));
  case 1: { float q = ref_ratio((float)s, (float)(top >> 1)); return u_of(q < -1.0f ? -1.0f : q); }   // max(q, -1)
  case 2: return u_of((float)v);
  case 3: return u_of((float)s);
  case 4: return v;
  case 5: return (uint32_t)s;
  default: return bits == 32u ? v : bits == 16u ? ref_h2f(v) : u_of(ref_small(v, bits));
  }
}
static void ref_split(uint32_t l, const uint32_t w[4], uint32_t c[4]) {
  uint32_t x = w[0];
  memcpy(c, w, 16);
  switch (l) {
  case 1: c[0] = x & 255u; c[1] = c[2] = c[3] = 0; break;
  case 2: c[0] = x & 65535u; c[1] = c[2] = c[3] = 0; break;
  case 3: c[0] = x & 255u; c[1] = x >> 8 & 255u; c[2] = c[3] = 0; break;
  case 5: c[0] = x & 65535u; c[1] = x >> 16; c[2] = c[3] = 0; break;
  case 6: c[0] = x & 2047u; c[1] = x >> 11 & 2047u; c[2] = x >> 22; c[3] = 0; break;
  case 7: c[0] = x & 1023u; c[1] = x >> 10 & 2047u; c[2] = x >> 21; c[3] = 0; break;
  case 8: c[0] = x & 3u; c[1] = x >> 2 & 1023u; c[2] = x >> 12 & 1023u; c[3] = x >> 22; break;
  case 9: c[0] = x & 1023u; c[1] = x >> 10 & 1023u; c[2] = x >> 20 & 1023u; c[3] = x >> 30; break;
  case 10: c[0] = x & 255u; c[1] = x >> 8 & 255u; c[2] = x >> 16 & 255u; c[3] = x >> 24; break;
  case 12: c[0] = x & 65535u; c[1] = x >> 16; c[2] = w[1] & 65535u; c[3] = w[1] >> 16; break;
  default: break;
  }
}
// g_fetch with sel 0xfac (MTBUF: emit2 passes the identity selector) and an in-bounds element; want = cnt.
static void ref_fetch(uint32_t format, const uint32_t w[4], uint32_t want, uint32_t out[4]) {
  uint32_t f[2];
  ref_format(format, f);
  uint32_t n = ref_bytes(f[0]), v[4] = {0, 0, 0, 0};
  int whole = f[1] == 4u || f[1] == 5u;
  if (n) {
    uint32_t raw[4] = {0, 0, 0, 0};
    if (n == 1u) raw[0] = w[0] & 0xffu;
    else if (n == 2u) raw[0] = w[0] & 0xffffu;
    else for (uint32_t k = 0; k < n / 4u; k++) raw[k] = w[k];
    uint32_t c[4], bits[4];
    ref_split(f[0], raw, c);
    ref_bits(f[0], bits);
    for (int k = 0; k < 4; k++) v[k] = ref_decode1(c[k], bits[k], f[1]);
    if (!bits[3]) v[3] = whole ? 1u : 0x3f800000u;
  }
  for (uint32_t k = 0; k < 4; k++) out[k] = k < want ? v[k] : 0u;
}

// The DXIL lowering as a CPU model: the descriptors of dxil_fmt.h and the arithmetic of dxUnpackTypedSpec (dxil_emit.c) for each mode, then the
// extended formats (scaled, packed, w).
static uint32_t mdl_unorm(uint32_t u, float inv, float d) { float x = (float)u, q = x * inv; return u_of(fmaf(fmaf(q, -d, x), inv, q)); }
static uint32_t mdl_snorm(int32_t s, float inv) { float f = (float)s * inv; return u_of(f < -1.0f ? -1.0f : f); }
static uint32_t mdl_byte(unsigned mode, uint32_t b) {
  int32_t s = (int8_t)b;
  if (mode == 22u || mode == 27u || mode == 14u) return mdl_unorm(b, 1.0f / 255.0f, 255.0f);
  if (mode == 23u || mode == 28u || mode == 15u) return mdl_snorm(s, 1.0f / 127.0f);
  if (mode == 24u || mode == 29u || mode == 30u) return (uint32_t)s;
  return b;
}
static uint32_t mdl_half(unsigned mode, uint32_t h) {
  int32_t s = (int16_t)h;
  if (mode == 11u || mode == 10u || mode == 9u) return ref_h2f(h);
  if (mode == 25u || mode == 12u || mode == 16u) return mdl_unorm(h, 1.0f / 65535.0f, 65535.0f);
  if (mode == 26u || mode == 13u || mode == 17u) return mdl_snorm(s, 1.0f / 32767.0f);
  if (mode == 20u || mode == 21u || mode == 18u) return (uint32_t)s;
  return h;
}
static void mdl_mode(unsigned mode, unsigned cnt, const uint32_t w[4], uint32_t p[4]) {
  uint32_t bit = mode < 31u ? 1u << mode : 0u;
  p[0] = p[1] = p[2] = p[3] = 0;
  if (mode == 0u || mode == 4u || mode == 19u || mode == 5u) {
    unsigned nch = mode == 0u ? 1u : mode == 4u ? 2u : mode == 19u ? 3u : 4u;
    for (unsigned k = 0; k < cnt && k < nch; k++) p[k] = w[k];
    return;
  }
  if (bit & 0x01C00008u) { p[0] = mdl_byte(mode, w[0] & 0xffu); return; }   // sub_idx 0: an aligned element
  if (bit & 0x3E100806u) {
    uint32_t p16 = w[0];
    if (bit & 0x38000004u) { p[0] = mdl_byte(mode, p16 & 0xffu); if (cnt >= 2u) p[1] = mdl_byte(mode, p16 >> 8 & 0xffu); }
    else p[0] = mdl_half(mode, p16 & 0xffffu);
    return;
  }
  if (bit & 0x4000C080u) { for (unsigned k = 0; k < cnt && k < 4u; k++) p[k] = mdl_byte(mode, w[0] >> (8u * k) & 0xffu); return; }
  unsigned nch = (bit & 0x00070300u) ? 4u : 2u;
  for (unsigned k = 0; k < cnt && k < nch; k++) {
    uint32_t src = k < 2u ? w[0] : w[1];
    p[k] = mdl_half(mode, (k & 1u) ? src >> 16 : src & 0xffffu);
  }
}
static uint32_t mdl_field(uint32_t v, unsigned bits, unsigned num) {   // dxDecodeField
  uint32_t top = (1u << bits) - 1u;
  int32_t s = (int32_t)(v << (32u - bits)) >> (32u - bits);
  switch (num) {
  case DXF_UNORM: return u_of(ref_ratio((float)v, (float)top));
  case DXF_SNORM: { float q = ref_ratio((float)s, (float)(top >> 1)); return u_of(fmaxf(q, -1.0f)); }
  case DXF_USCALED: return u_of((float)v);
  case DXF_SSCALED: return u_of((float)s);
  case DXF_UINT: return v;
  case DXF_SINT: return (uint32_t)s;
  default: {   // DXF_FLOAT, 10 / 11 bits
    uint32_t m = bits - 5u, e = v >> m, f = v & ((1u << m) - 1u);
    if (e == 31u) return 0x7f800000u | f << (23u - m);
    if (e) return (e + 112u) << 23 | f << (23u - m);
    return u_of((float)f * f_of((127u - 14u - m) << 23));
  }
  }
}
// 1: lowered (out = the four result registers), 0: refused (dxFail).
static int mdl_load(uint32_t fmt, unsigned cnt, const uint32_t w[4], uint32_t out[4]) {
  DxFmtDesc d;
  out[0] = out[1] = out[2] = out[3] = 0;
  if (!dxFmtDescribe(fmt, &d)) return g_plant == P_FMT78_ACCEPTED;   // fmt > 77: fail closed
  if (d.layout == DXF_L_NONE) {
    if (g_plant == P_FMT0_RAW) out[0] = w[0];
    return 1;
  }
  if (d.legacy_mode >= 0) {
    mdl_mode((unsigned)d.legacy_mode, cnt, w, out);
    if (d.num == DXF_USCALED || d.num == DXF_SSCALED)
      for (unsigned k = 0; k < cnt && k < d.nch; k++)
        out[k] = (d.num == DXF_SSCALED && g_plant != P_SSCALED_AS_UINT) ? u_of((float)(int32_t)out[k]) : u_of((float)out[k]);
  } else {
    if (g_plant == P_FMT50_RAW && fmt == 50u) { out[0] = w[0]; return 1; }
    for (unsigned k = 0; k < cnt && k < d.nch; k++) {
      unsigned off = d.off[k], bits = d.bits[k];
      if (g_plant == P_SWAP_8_9 && d.layout == DXF_L_10_10_10_2) { static const uint8_t o9[4] = {0, 10, 20, 30}, b9[4] = {10, 10, 10, 2}; off = o9[k]; bits = b9[k]; }
      uint32_t v = (w[0] >> off) & ((1u << bits) - 1u);
      out[k] = mdl_field(v, bits, d.num);
      if (g_plant == P_SMALL_NO_DENORM && d.num == DXF_FLOAT && (v >> (bits - 5u)) == 0u) out[k] = 0u;
    }
  }
  if (cnt == 4u && d.nch < 4u && g_plant != P_W_DEFAULT_ZERO) out[3] = d.w_one;
  return 1;
}

static uint64_t g_rng = 0x9e3779b97f4a7c15ull;
static uint32_t rnd(void) { g_rng ^= g_rng << 13; g_rng ^= g_rng >> 7; g_rng ^= g_rng << 17; return (uint32_t)(g_rng >> 11); }

// The plain 8 / 16-bit SNORM modes multiply by 1/127 (1/32767) where formats.metal divides once (g_ratio): <= 1 ulp. Every other component must match
// bit for bit.
static int ulp1(uint32_t a, uint32_t b) { return (a > b ? a - b : b - a) <= 1u && (a >> 31) == (b >> 31); }

static void run_model(void) {
  unsigned exact = 0, snorm_ulp = 0, refused = 0, lowered = 0;
  for (uint32_t fmt = 0; fmt < 128u; fmt++) {
    DxFmtDesc d;
    int ok_desc = dxFmtDescribe(fmt, &d);
    uint32_t rf[2];
    ref_format(fmt, rf);
    if (ok_desc) {
      check(d.layout == rf[0] && (d.layout == 0u || d.num == rf[1]), "fmt %u: layout/num %u/%u, formats.metal %u/%u", fmt, d.layout, d.num, rf[0], rf[1]);
      uint32_t bits[4];
      ref_bits(rf[0], bits);
      unsigned nch = 0;
      for (int k = 0; k < 4; k++) nch += bits[k] != 0u;
      check(d.nch == nch, "fmt %u: nch %u, formats.metal %u", fmt, d.nch, nch);
      check(d.bytes == ref_bytes(rf[0]), "fmt %u: bytes %u, formats.metal %u", fmt, d.bytes, ref_bytes(rf[0]));
    }
    for (unsigned cnt = 1; cnt <= 4u; cnt++) {
      for (unsigned it = 0; it < 4096u; it++) {
        uint32_t w[4];
        for (int k = 0; k < 4; k++) w[k] = rnd();
        if (it < 64u) {   // edges: zero, all ones, each field at its extremes, float specials, denormals
          static const uint32_t e[16] = {0u, ~0u, 0x3ffu, 0xffc00u, 0x3ff00000u, 0xc0000000u, 0x7fffffffu, 0x80000000u,
                                         0x7c0u, 0x7ffu, 0x3fu, 0x1u, 0x200u, 0x1ff7ffu, 0x80200801u, 0x55555555u};
          w[0] = e[it & 15u];
          w[1] = e[(it >> 4) & 15u];
        }
        uint32_t want[4], got[4];
        ref_fetch(fmt, w, cnt, want);
        int low = mdl_load(fmt, cnt, w, got);
        if (it == 0u && cnt == 4u) { if (low) lowered++; else refused++; }
        if (!low) {
          check(fmt > 77u, "fmt %u refused", fmt);
          break;
        }
        check(fmt <= 77u, "fmt %u lowered (must fail closed)", fmt);
        if (fmt > 77u) break;
        for (unsigned k = 0; k < 4u; k++) {
          if (got[k] == want[k] || (isnan(f_of(got[k])) && isnan(f_of(want[k])) && got[k] == want[k])) { exact++; continue; }
          int legacy_snorm = d.legacy_mode >= 0 && d.num == DXF_SNORM && d.layout != DXF_L_10_10_10_2 && d.layout != DXF_L_2_10_10_10;
          if (legacy_snorm && ulp1(got[k], want[k])) { snorm_ulp++; continue; }
          check(0, "fmt %u cnt %u w0=0x%08x w1=0x%08x: ch%u = 0x%08x, formats.metal 0x%08x", fmt, cnt, w[0], w[1], k, got[k], want[k]);
          k = 4u;
          it = 1u << 30;
        }
      }
    }
  }
  if (!g_quiet)
    printf("  [model] formats 0..127 x cnt 1..4 x 4096 words: %u lowered, %u refused (fmt > 77); %u components exact, "
           "%u legacy 8/16-bit SNORM within 1 ulp (pre-existing)\n", lowered, refused, exact, snorm_ulp);
  check(refused == 50u && lowered == 78u, "model: %u lowered / %u refused (want 78 / 50)", lowered, refused);
}

// dynamic V# (buffer_load_format / buffer_store_format): DST_SEL, missing w, out of bounds, stores
static uint32_t ref_select(uint32_t s, const uint32_t v[4], int integer) { return s >= 4u ? v[s - 4u] : s == 1u ? (integer ? 1u : 0x3f800000u) : 0u; }
// g_fetch with selector sel; in = 0: the element is out of bounds (v = 0, the selector still applies).
static void ref_fetch_sel(uint32_t format, uint32_t sel, const uint32_t w[4], uint32_t want, int in, uint32_t out[4]) {
  uint32_t v[4] = {0, 0, 0, 0}, f[2];
  ref_format(format, f);
  int whole = f[1] == 4u || f[1] == 5u;
  if (in) ref_fetch(format, w, 4u, v);
  for (uint32_t k = 0; k < 4u; k++) out[k] = k < want ? ref_select(sel >> (3u * k) & 7u, v, whole) : 0u;
}
static uint32_t ref_f2u(float a) { return a >= 4294967296.0f ? ~0u : a > 0.0f ? (uint32_t)a : 0u; }
static int32_t ref_f2i(float a) { return a >= 2147483648.0f ? 0x7fffffff : a < -2147483648.0f ? (int32_t)0x80000000u : a == a ? (int32_t)a : 0; }
static uint32_t ref_toSmall(float x, uint32_t bits) {
  uint32_t m = bits - 5u, u = u_of(x), e = u >> 23 & 255u, f = u & 0x7fffffu;
  if (e == 255u && f) return 31u << m | 1u << (m - 1u);
  if (u >> 31) return 0u;
  if (e == 255u) return 31u << m;
  int x5 = (int)e - 112;
  uint32_t full = f | 0x800000u, shift = 23u - m;
  if (x5 <= 0) { if (x5 < -(int)m - 1) return 0u; shift += (uint32_t)(1 - x5); x5 = 0; } else full = f | (uint32_t)x5 << 23;
  uint32_t r = full >> shift, rest = full & ((1u << shift) - 1u), mid = 1u << (shift - 1u);
  r += rest > mid || (rest == mid && (r & 1u)) ? 1u : 0u;
  return r < (31u << m) ? r : 31u << m;
}
static uint32_t ref_encode1(uint32_t v, uint32_t bits, uint32_t num) {
  if (!bits) return 0u;
  uint32_t top = bits >= 32u ? ~0u : (1u << bits) - 1u;
  float x = f_of(v);
  switch (num) {
  case 0: { float c = x != x ? 0.0f : x < 0.0f ? 0.0f : x > 1.0f ? 1.0f : x; return (uint32_t)rintf(c * (float)top); }
  case 1: return (uint32_t)(int32_t)rintf((x != x ? 0.0f : fminf(fmaxf(x, -1.0f), 1.0f)) * (float)(top >> 1)) & top;
  case 2: { uint32_t a = ref_f2u(x); return a < top ? a : top; }
  case 3: { int32_t a = ref_f2i(x), lo = -(int32_t)(top >> 1) - 1, hi = (int32_t)(top >> 1); return (uint32_t)(a < lo ? lo : a > hi ? hi : a) & top; }
  case 4: return v < top ? v : top;
  case 5: { if (bits == 32u) return v; int32_t a = (int32_t)v, lo = -(int32_t)(top >> 1) - 1, hi = (int32_t)(top >> 1); return (uint32_t)(a < lo ? lo : a > hi ? hi : a) & top; }
  default: return bits == 32u ? v : ref_toSmall(x, bits);
  }
}
// g_put (in bounds): the element's words r[0..n/4) (n = 1 / 2: r[0]'s low bytes); 0: nothing is written.
static int ref_put(uint32_t format, uint32_t sel, const uint32_t v[4], uint32_t r[4]) {
  uint32_t f[2];
  ref_format(format, f);
  uint32_t n = ref_bytes(f[0]), bits[4], c[4], x[4] = {0, 0, 0, 0};
  if (!n) return 0;
  ref_bits(f[0], bits);
  for (uint32_t k = 0; k < 4u; k++) for (uint32_t s = 0; s < 4u; s++) if ((sel >> (3u * s) & 7u) == 4u + k) { x[k] = v[s]; break; }
  for (uint32_t k = 0; k < 4u; k++) c[k] = ref_encode1(x[k], bits[k], f[1]);
  memcpy(r, c, 16);
  switch (f[0]) {
  case 3: r[0] = c[0] | c[1] << 8; break;
  case 5: r[0] = c[0] | c[1] << 16; break;
  case 6: r[0] = c[0] | c[1] << 11 | c[2] << 22; break;
  case 7: r[0] = c[0] | c[1] << 10 | c[2] << 21; break;
  case 8: r[0] = c[0] | c[1] << 2 | c[2] << 12 | c[3] << 22; break;
  case 9: r[0] = c[0] | c[1] << 10 | c[2] << 20 | c[3] << 30; break;
  case 10: r[0] = c[0] | c[1] << 8 | c[2] << 16 | c[3] << 24; break;
  case 12: r[0] = c[0] | c[1] << 16; r[1] = c[2] | c[3] << 16; break;
  default: break;
  }
  return (int)n;
}

static int fast_mode_four(int mode) { return mode == 5 || mode == 7 || mode == 8 || mode == 9 || mode == 14 || mode == 15 || mode == 16 || mode == 17 || mode == 18 || mode == 30; }
// dxEmitDynFormatLoad: in bounds -> out; oob -> the out-of-bounds value.
static void mdl_dyn_load(uint32_t fmt, uint32_t sel, unsigned cnt, const uint32_t w[4], uint32_t out[4], uint32_t oob[4]) {
  DxFmtDesc d;
  int known = dxFmtDescribe(fmt, &d);
  int legacy = known && d.legacy_mode >= 0 && d.num != DXF_USCALED && d.num != DXF_SSCALED;
  uint32_t selm = (1u << (3u * cnt)) - 1u;
  int fast = legacy && (sel & selm) == (0xfacu & selm) && (cnt < 4u || fast_mode_four(d.legacy_mode));
  memset(out, 0, 16);
  memset(oob, 0, 16);
  if (fast) { mdl_mode((unsigned)d.legacy_mode, cnt, w, out); return; }
  uint32_t v[4] = {0, 0, 0, 0};
  int whole = known && (d.num == DXF_UINT || d.num == DXF_SINT);
  uint32_t one = whole ? 1u : 0x3f800000u;
  if (known && d.layout != DXF_L_NONE) {
    if (d.legacy_mode >= 0) {
      mdl_mode((unsigned)d.legacy_mode, 4u, w, v);
      if (d.num == DXF_USCALED) for (int k = 0; k < 4; k++) v[k] = u_of((float)v[k]);
      if (d.num == DXF_SSCALED) for (int k = 0; k < 4; k++) v[k] = u_of((float)(int32_t)v[k]);
    } else {
      for (unsigned k = 0; k < d.nch; k++) v[k] = mdl_field((w[0] >> d.off[k]) & ((1u << d.bits[k]) - 1u), d.bits[k], d.num);
    }
    if (d.nch < 4u) v[3] = one;
  }
  for (unsigned k = 0; k < cnt; k++) {
    uint32_t sk = sel >> (3u * k) & 7u;
    out[k] = sk >= 4u ? v[sk - 4u] : sk == 1u ? one : 0u;
    oob[k] = sk == 1u ? one : 0u;
  }
}
// The store packing of the UINT / SINT twins (dxPackByteCh / dxPackHalfCh / raw): SCALED stores only.
static int mdl_twin_put(int mode, const uint32_t x[4], uint32_t r[4]) {
  memset(r, 0, 16);
  int sint = mode == 24 || mode == 20 || mode == 29 || mode == 21 || mode == 30 || mode == 18;
  uint32_t top = (mode == 3 || mode == 24 || mode == 2 || mode == 29 || mode == 7 || mode == 30) ? 0xffu : 0xffffu;
  uint32_t c[4];
  for (int k = 0; k < 4; k++) {
    int32_t lo = -(int32_t)(top >> 1) - 1, hi = (int32_t)(top >> 1), a = (int32_t)x[k];
    c[k] = sint ? (uint32_t)(a < lo ? lo : a > hi ? hi : a) & top : (x[k] < top ? x[k] : top);
  }
  switch (mode) {
  case 3: case 24: r[0] = c[0]; return 1;
  case 1: case 20: r[0] = c[0]; return 2;
  case 2: case 29: r[0] = c[0] | c[1] << 8; return 2;
  case 6: case 21: r[0] = c[0] | c[1] << 16; return 4;
  case 7: case 30: r[0] = c[0] | c[1] << 8 | c[2] << 16 | c[3] << 24; return 4;
  default: r[0] = c[0] | c[1] << 16; r[1] = c[2] | c[3] << 16; return 8;   // 8, 18
  }
}
static uint32_t mdl_encode(uint32_t xv, unsigned bits, unsigned num) {   // dxEncodePackedDyn, one component
  uint32_t top = (1u << bits) - 1u, half = top >> 1;
  int32_t lo = -1 - (int32_t)half;
  float x = f_of(xv);
  switch (num) {
  case DXF_UNORM: return (uint32_t)rintf((x != x ? 0.0f : fminf(fmaxf(x, 0.0f), 1.0f)) * (float)top);
  case DXF_SNORM: return (uint32_t)(int32_t)rintf((x != x ? 0.0f : fminf(fmaxf(x, -1.0f), 1.0f)) * (float)half) & top;
  case DXF_USCALED: { uint32_t a = ref_f2u(x); return a < top ? a : top; }
  case DXF_SSCALED: { int32_t a = ref_f2i(x); return (uint32_t)(a < lo ? lo : a > (int32_t)half ? (int32_t)half : a) & top; }
  case DXF_UINT: return xv < top ? xv : top;
  case DXF_SINT: { int32_t a = (int32_t)xv; return (uint32_t)(a < lo ? lo : a > (int32_t)half ? (int32_t)half : a) & top; }
  default: return ref_toSmall(x, bits);
  }
}
// The dynamic store of the new paths (SCALED, packed, no element, any selector): 0 = no write, else bytes.
static int mdl_dyn_put(uint32_t fmt, uint32_t sel, const uint32_t v[4], uint32_t r[4]) {
  DxFmtDesc d;
  memset(r, 0, 16);
  if (!dxFmtDescribe(fmt, &d) || d.layout == DXF_L_NONE) return 0;
  uint32_t x[4] = {0, 0, 0, 0};
  for (unsigned k = 0; k < 4u; k++) for (unsigned j = 4u; j-- > 0u;) if ((sel >> (3u * j) & 7u) == 4u + k) x[k] = v[j];
  if (d.legacy_mode < 0) {
    for (unsigned k = 0; k < d.nch; k++) r[0] |= mdl_encode(x[k], d.bits[k], d.num) << d.off[k];
    return 4;
  }
  if (d.num == DXF_USCALED) for (int k = 0; k < 4; k++) x[k] = ref_f2u(f_of(x[k]));
  if (d.num == DXF_SSCALED) for (int k = 0; k < 4; k++) x[k] = (uint32_t)ref_f2i(f_of(x[k]));
  return mdl_twin_put(d.legacy_mode, x, r);
}
static uint32_t rnd(void);
static uint32_t rnd_f32(void) {   // floats around the encodable ranges, specials, denormals, raw ints
  static const uint32_t sp[8] = {0x7fc00000u, 0xff800000u, 0x7f800000u, 0x80000000u, 0x00000001u, 0x38800000u, 0x477fe000u, 0x37800000u};
  uint32_t r = rnd();
  switch (r & 7u) {
  case 0: return sp[(r >> 3) & 7u];
  case 1: return rnd();
  case 2: return (r >> 3) & 0xfffu;
  default: return u_of(((float)(int32_t)(rnd() & 0x3ffffu) - 131072.0f) / (float)(1u << ((r >> 3) & 15u)));
  }
}
static void run_model_dyn(void) {
  unsigned loads = 0, stores = 0, slow = 0, snorm_ulp = 0;
  for (uint32_t fmt = 0; fmt < 128u; fmt++) {
    DxFmtDesc d;
    int known = dxFmtDescribe(fmt, &d);
    for (unsigned it = 0; it < 6000u; it++) {
      unsigned cnt = 1u + (it & 3u);
      uint32_t w[4] = {rnd(), rnd(), rnd(), rnd()};
      uint32_t sel = (it % 3u) == 0u ? 0xfacu : (it % 3u) == 1u ? (0xfacu & ((1u << (3u * cnt)) - 1u)) | (rnd() & ~((1u << (3u * cnt)) - 1u) & 0xfffu) : rnd() & 0xfffu;
      uint32_t want[4], got[4], oobw[4], oobg[4];
      ref_fetch_sel(fmt, sel, w, cnt, 1, want);
      ref_fetch_sel(fmt, sel, w, cnt, 0, oobw);
      mdl_dyn_load(fmt, sel, cnt, w, got, oobg);
      uint32_t selm = (1u << (3u * cnt)) - 1u;
      int fast = known && d.legacy_mode >= 0 && d.num != DXF_USCALED && d.num != DXF_SSCALED && (sel & selm) == (0xfacu & selm) &&
                 (cnt < 4u || fast_mode_four(d.legacy_mode));
      slow += !fast;
      loads++;
      for (unsigned k = 0; k < 4u; k++) {
        if (g_plant == P_W_DEFAULT_ZERO && !fast && k == 3u) got[k] = 0u;
        int legacy_snorm = known && d.legacy_mode >= 0 && d.num == DXF_SNORM;
        if (got[k] != want[k]) {
          if (legacy_snorm && ulp1(got[k], want[k])) { snorm_ulp++; continue; }
          check(0, "dyn load fmt %u sel 0x%03x cnt %u w0=0x%08x: ch%u 0x%08x, formats.metal 0x%08x", fmt, sel, cnt, w[0], k, got[k], want[k]);
          it = 1u << 30;
          break;
        }
        check(oobg[k] == oobw[k], "dyn load fmt %u sel 0x%03x cnt %u out of bounds: ch%u 0x%08x, formats.metal 0x%08x", fmt, sel, cnt, k, oobg[k], oobw[k]);
      }
      // stores: the extended formats (SCALED, packed, no element); the plain ones have packing of their own
      if (!known || d.layout == DXF_L_NONE || d.legacy_mode < 0 || d.num == DXF_USCALED || d.num == DXF_SSCALED) {
        uint32_t v[4] = {rnd_f32(), rnd_f32(), rnd_f32(), rnd_f32()}, rr[4], rm[4];
        if (d.num == DXF_UINT || d.num == DXF_SINT) for (int k = 0; k < 4; k++) if (it & 4u) v[k] = rnd() >> (rnd() & 31u);
        int nr = ref_put(fmt, sel, v, rr), nm = mdl_dyn_put(fmt, sel, v, rm);
        if (g_plant == P_SSCALED_AS_UINT && known && d.num == DXF_SSCALED && d.legacy_mode >= 0) nm = -1;
        stores++;
        check(nr == nm, "dyn store fmt %u sel 0x%03x: %d bytes, formats.metal %d", fmt, sel, nm, nr);
        uint32_t mask = nr == 1 ? 0xffu : nr == 2 ? 0xffffu : ~0u;
        for (int k = 0; k < (nr > 4 ? nr / 4 : nr ? 1 : 0); k++)
          if ((rm[k] & mask) != (rr[k] & mask)) {
            check(0, "dyn store fmt %u sel 0x%03x v=%08x %08x %08x %08x: word %d 0x%08x, formats.metal 0x%08x", fmt, sel, v[0], v[1], v[2], v[3], k, rm[k], rr[k]);
            it = 1u << 30;
            break;
          }
      }
    }
  }
  if (!g_quiet)
    printf("  [model dyn] %u loads (%u through the full decode; any selector, out of bounds), %u stores of the new paths: "
           "formats.metal exact, %u legacy SNORM components within 1 ulp (pre-existing)\n", loads, slow, stores, snorm_ulp);
}

// worklist (XnWorkItemHdr, as tests/shaders/shader_gate.c)
typedef struct {
  const void *geometry_lib, *pixel_lib, *compute_lib;
  size_t geometry_bytes, pixel_bytes, compute_bytes;
  uint8_t key[32];
  uint32_t simd, group[3], mesh;
  uint32_t targets;
  uint32_t format[8], depth_format, samples;
  uint8_t blend[8][8], depth[8], stencil_front[4], stencil_back[4];
  uint32_t write_mask[8];
  uint32_t strip_cut;
} PipeDesc;
typedef struct {
  uint32_t magic, kind, um, sm, want_rect, has_vfetch_map;
  uint8_t vfetch_slot[32], vfetch_instanced[32];
  uint32_t vfetch_step[32];
  PipeDesc desc;
  uint32_t blob_len[3];
} ItemHdr;
_Static_assert(sizeof(ItemHdr) == 496, "XnWorkItemHdr size");
_Static_assert(__builtin_offsetof(ItemHdr, blob_len) == 480, "XnWorkItemHdr blob_len");

typedef struct { const ItemHdr *h; const uint8_t *b[3]; } Item;
static uint8_t *g_corpus;
static size_t g_corpus_n;
static Item *g_items;
static uint32_t g_nitems;

static uint8_t *slurp(const char *path, size_t *n) {
  FILE *f = fopen(path, "rb");
  if (!f) return NULL;
  fseek(f, 0, SEEK_END);
  long sz = ftell(f);
  fseek(f, 0, SEEK_SET);
  uint8_t *b = sz > 0 ? malloc((size_t)sz) : NULL;
  if (b && fread(b, 1, (size_t)sz, f) != (size_t)sz) { free(b); b = NULL; }
  fclose(f);
  *n = (size_t)sz;
  return b;
}
static int load_items(const char *path) {
  g_corpus = slurp(path, &g_corpus_n);
  if (!g_corpus) return 0;
  size_t cap = 4096;
  g_items = calloc(cap, sizeof *g_items);
  for (size_t off = 0; off + sizeof(ItemHdr) <= g_corpus_n;) {
    const ItemHdr *x = (const ItemHdr *)(g_corpus + off);
    if (x->magic != 0x31574E58u) break;
    size_t o = off + sizeof(ItemHdr);
    if (g_nitems == cap) g_items = realloc(g_items, (cap *= 2) * sizeof *g_items);
    Item *it = &g_items[g_nitems++];
    it->h = x;
    for (int k = 0; k < 3; k++) { it->b[k] = x->blob_len[k] ? g_corpus + o : NULL; o += x->blob_len[k]; }
    if (o > g_corpus_n) return 0;
    off = o;
  }
  return g_nitems > 0;
}
// gfx_device.c gfxHash: the guest hash gfxStageRouteFlags and PASS_PROF name programs by.
static uint64_t ghash(const void *p, size_t n) {
  const uint8_t *b = p;
  uint64_t h = 0xcbf29ce484222325ull, w;
  for (; n >= 8; b += 8, n -= 8) { memcpy(&w, b, 8); h = (h ^ w) * 0x100000001b3ull; h ^= h >> 29; }
  for (; n; b++, n--) h = (h ^ *b) * 0x100000001b3ull;
  return h;
}
static void sha_hex(const void *p, size_t n, char out[65]) {
  uint8_t d[32];
  CC_SHA256(p, (CC_LONG)n, d);
  for (int i = 0; i < 32; i++) snprintf(out + 2 * i, 3, "%02x", d[i]);
}
static int dual_source_blend(const PipeDesc *e) {
  if (!e->targets || !e->blend[0][0]) return 0;
  static const uint32_t slots[4] = {1, 2, 4, 5};
  for (int k = 0; k < 4; k++) if (e->blend[0][slots[k]] >= 15 && e->blend[0][slots[k]] <= 18) return 1;
  return 0;
}

// emitter taps
typedef struct { uint8_t path, fmt, cnt, store; } Site;
#define MAX_SITES 1024u
static Site g_sites[MAX_SITES];
static unsigned g_nsites;
static int g_skip_msc;
static char g_dxil_sha[65];
static size_t g_dxil_n;
static void tap_site(unsigned path, unsigned fmt, unsigned cnt, int store) {
  if (g_nsites < MAX_SITES) g_sites[g_nsites++] = (Site){(uint8_t)path, (uint8_t)fmt, (uint8_t)cnt, (uint8_t)(store != 0)};
}
static int tap_blob(const uint8_t *p, size_t n) {
  sha_hex(p, n, g_dxil_sha);
  g_dxil_n = n;
  return g_skip_msc;
}

typedef struct {
  int ok;              // DXIL serialized (and, with MSC, converted)
  char why[160];
  char dxil[65], mlib[65];
  Site sites[64];
  unsigned nsites;     // distinct sites (first 64)
  unsigned nraw;       // sites lowered (with repeats: retries, wave halves)
  size_t dxil_n;
  double ms;           // gpuCompileMscOnly wall time
  gpuResult r;         // with MSC: the library (caller gpuFree)
} Res;

// Lowers one stage through gpuc2 -> DXIL (-> MSC unless skip_msc) with the options of play.
static void lower_prog(const gpuProgram *pp, const ShaderCompileOpts *so, int skip_msc, Res *o) {
  memset(o, 0, sizeof *o);
  gpuOptions go;
  shaderBuildGpuOptions(so, &go);
  g_nsites = 0;
  g_dxil_sha[0] = 0;
  g_skip_msc = skip_msc;
  g_dxil_n = 0;
  struct timespec t0, t1;
  clock_gettime(CLOCK_MONOTONIC, &t0);
  gpuErr e = gpuCompileMscOnly(pp, &go, &o->r);
  clock_gettime(CLOCK_MONOTONIC, &t1);
  o->ms = (double)(t1.tv_sec - t0.tv_sec) * 1e3 + (double)(t1.tv_nsec - t0.tv_nsec) / 1e6;
  memcpy(o->dxil, g_dxil_sha, sizeof o->dxil);
  o->dxil_n = g_dxil_n;
  o->nraw = g_nsites;
  for (unsigned i = 0; i < g_nsites; i++) {
    unsigned j = 0;
    while (j < o->nsites && memcmp(&o->sites[j], &g_sites[i], sizeof(Site))) j++;
    if (j == o->nsites && o->nsites < 64u) o->sites[o->nsites++] = g_sites[i];
  }
  if (e == GPU_OK) {
    o->ok = 1;
    sha_hex(o->r.lib, o->r.bytes, o->mlib);
  } else {
    snprintf(o->why, sizeof o->why, "%s", o->r.why[0] ? o->r.why : "msc refused");
    gpuFree(&o->r);
    if (skip_msc && strstr(o->why, "blob tap")) o->ok = 1;
  }
}
static void lower_stage(const uint8_t *blob, size_t len, const ShaderCompileOpts *so, int skip_msc, Res *o) {
  gpuProgram p;
  memset(&p, 0, sizeof p);
  char why[160];
  if (gpuOpen(blob, len, &p, why) != GPU_OK) { memset(o, 0, sizeof *o); snprintf(o->why, sizeof o->why, "%s", why); return; }
  lower_prog(&p, so, skip_msc, o);
  gpuClose(&p);
}

// the stages, listed as in play
typedef struct {
  int stage;            // GPU_* of the blob
  uint32_t item, blob;  // first item, blob index (0 geometry, 1 pixel, 2 compute)
  ShaderCompileOpts so;
  char key[160];
} Stage;
static Stage *g_stages;
static uint32_t g_nstages, g_cap_stages;

static ShaderCompileOpts base_opts(void) {
  ShaderCompileOpts o;
  memset(&o, 0, sizeof o);
  o.flags = SHADER_OPT_ENGINE_ABI | SHADER_OPT_FAST_MATH | SHADER_OPT_ENV_RESOLVED | SHADER_OPT_NATIVE_BIND;
  return o;
}
static int intern(uint32_t item, uint32_t blob, const ShaderCompileOpts *so) {
  const Item *it = &g_items[item];
  char bsha[65], osha[65];
  sha_hex(it->b[blob], it->h->blob_len[blob], bsha);
  sha_hex(so, sizeof *so, osha);
  char key[160];
  snprintf(key, sizeof key, "%u:%.64s:%.16s", blob, bsha, osha);
  for (uint32_t i = 0; i < g_nstages; i++) if (!strcmp(g_stages[i].key, key)) return 0;
  if (g_nstages == g_cap_stages) g_stages = realloc(g_stages, (g_cap_stages = g_cap_stages ? 2 * g_cap_stages : 4096) * sizeof *g_stages);
  Stage *s = &g_stages[g_nstages++];
  memset(s, 0, sizeof *s);
  s->item = item;
  s->blob = blob;
  s->so = *so;
  memcpy(s->key, key, sizeof key);
  return 1;
}
static void enumerate(void) {
  g_nstages = 0;
  uint8_t *ps_ok = calloc(g_nitems, 1);
  gpuReflect *ps_r = calloc(g_nitems, sizeof *ps_r);
  for (uint32_t i = 0; i < g_nitems; i++) {   // pass 1: CS, PS
    const ItemHdr *h = g_items[i].h;
    ShaderCompileOpts o = base_opts();
    if (h->kind == 2u) { if (g_items[i].b[2]) intern(i, 2, &o); continue; }
    if (!g_items[i].b[1]) continue;
    o.flags |= SHADER_OPT_COMPACT_ATTRS | (dual_source_blend(&h->desc) ? SHADER_OPT_DUAL_SOURCE_BLEND : 0u);
    o.target_uint_mask = h->um;
    o.target_sint_mask = h->sm;
    intern(i, 1, &o);
    // The PS's reflected attribute masks (shader_gate pass 1: the MSL translation) feed the VS / MS options.
    gpuProgram p;
    memset(&p, 0, sizeof p);
    char why[160];
    if (gpuOpen(g_items[i].b[1], h->blob_len[1], &p, why) != GPU_OK) continue;
    ShaderCompileOpts mo = o;
    mo.flags &= ~SHADER_OPT_NATIVE_BIND;
    gpuOptions go;
    shaderBuildGpuOptions(&mo, &go);
    char *text = NULL;
    size_t n = 0;
    if (gpuTranslateOpts(&p, &go, &text, &n, &ps_r[i], why) == GPU_OK) ps_ok[i] = 1;
    free(text);
    gpuClose(&p);
  }
  for (uint32_t i = 0; i < g_nitems; i++) {   // pass 2: VS, MS
    const ItemHdr *h = g_items[i].h;
    if (h->kind == 2u || !g_items[i].b[0] || (g_items[i].b[1] && !ps_ok[i])) continue;
    ShaderCompileOpts o = base_opts();
    o.flags |= SHADER_OPT_COMPACT_ATTRS | (h->want_rect == 2u && h->kind < 2u ? SHADER_OPT_CONSERVATIVE : h->kind || !h->want_rect ? 0u : SHADER_OPT_RECT);
    if (h->kind == 0u && h->has_vfetch_map) {
      o.has_vfetch_map = 1;
      memcpy(o.vfetch_slot, h->vfetch_slot, sizeof o.vfetch_slot);
      memcpy(o.vfetch_instanced, h->vfetch_instanced, sizeof o.vfetch_instanced);
      memcpy(o.vfetch_step, h->vfetch_step, sizeof o.vfetch_step);
    }
    if (g_items[i].b[1]) {
      o.extra_attr_mask = ps_r[i].attr_read_a;
      o.extra_attr_l_mask = ps_r[i].attr_read_l;
      o.extra_attr_h_mask = ps_r[i].attr_read_h;
      o.attr_width_a = ps_r[i].attr_width_a;
    }
    intern(i, 0, &o);
  }
  free(ps_ok);
  free(ps_r);
}
static const char *stage_name(uint32_t blob, const ItemHdr *h) { return blob == 2u ? "CS" : blob == 1u ? "PS" : h->kind == 1u ? "MS" : "VS"; }

// --stages: one line per unique stage.
//   <ST> <item> <guest hash> <stage key> <DXIL|MSC|REF> <dxil sha256|-> <mlib sha256|-> [why] | sites path:fmt:cnt:st ...
static int run_stages(const char *out_path, int msc, const char *keys_path) {
  FILE *out = fopen(out_path, "w");
  if (!out) return 2;
  enumerate();
  size_t keys_n = 0;
  char *keys = keys_path ? (char *)slurp(keys_path, &keys_n) : NULL;
  if (keys) { keys = realloc(keys, keys_n + 1); keys[keys_n] = 0; }
  unsigned n_ok = 0, n_ref = 0, n_tb = 0;
  for (uint32_t i = 0; i < g_nstages; i++) {
    const Stage *s = &g_stages[i];
    if (keys && !strstr(keys, s->key)) continue;
    const Item *it = &g_items[s->item];
    Res r;
    lower_stage(it->b[s->blob], it->h->blob_len[s->blob], &s->so, !msc, &r);
    fprintf(out, "%s %u %016llx %s %s %s %s", stage_name(s->blob, it->h), s->item,
            (unsigned long long)ghash(it->b[s->blob], it->h->blob_len[s->blob]), s->key,
            r.ok ? (msc ? "MSC" : "DXIL") : "REF", r.ok ? r.dxil : "-", r.ok && msc ? r.mlib : "-");
    if (!r.ok) { for (char *c = r.why; *c; c++) if (*c == ' ' || *c == '|' || *c == '\n') *c = '_'; fprintf(out, " %s", r.why); }
    fprintf(out, " sz=%zu n=%u ms=%.1f |", r.dxil_n, r.nraw, r.ms);
    for (unsigned k = 0; k < r.nsites; k++)
      fprintf(out, " %u:%u:%u:%u", r.sites[k].path, r.sites[k].fmt, r.sites[k].cnt, r.sites[k].store);
    fprintf(out, "\n");
    if (r.ok) n_ok++; else n_ref++;
    if (r.nsites) n_tb++;
    gpuFree(&r.r);
  }
  fprintf(out, "# stages %u lowered %u refused %u with typed-buffer sites %u\n", g_nstages, n_ok, n_ref, n_tb);
  fclose(out);
  free(keys);
  printf("  [stages] %u unique stages: %u lowered (%s), %u refused, %u with typed-buffer sites -> %s\n", g_nstages, n_ok,
         msc ? "DXIL + MSC" : "DXIL", n_ref, n_tb, out_path);
  return 0;
}

// The first stage of guest hash gh (any kind): index into g_stages, or -1.
static int stage_of(uint64_t gh) {
  for (uint32_t i = 0; i < g_nstages; i++) {
    const Item *it = &g_items[g_stages[i].item];
    if (ghash(it->b[g_stages[i].blob], it->h->blob_len[g_stages[i].blob]) == gh) return (int)i;
  }
  return -1;
}
// --mlib GHASH OUT: the stage's MSC library (for air-opt).
static int run_mlib(const char *gh_hex, const char *out_path) {
  enumerate();
  int si = stage_of(strtoull(gh_hex, NULL, 16));
  if (si < 0) { fprintf(stderr, "no stage %s\n", gh_hex); return 2; }
  const Stage *s = &g_stages[si];
  const Item *it = &g_items[s->item];
  Res r;
  lower_stage(it->b[s->blob], it->h->blob_len[s->blob], &s->so, 0, &r);
  if (!r.ok) { fprintf(stderr, "%s refused: %s\n", gh_hex, r.why); return 1; }
  FILE *f = fopen(out_path, "wb");
  if (!f) return 2;
  fwrite(r.r.lib, 1, r.r.bytes, f);
  fclose(f);
  printf("%s %s mlib %zu bytes dxil %s\n", gh_hex, s->key, r.r.bytes, r.dxil);
  gpuFree(&r.r);
  return 0;
}

// real shaders (needs --corpus)
// The options of item i's geometry (MS / VS) stage: its PS's reflected attribute masks, as enumerate() pass 2.
static int geom_stage(uint32_t i, Stage *st) {
  const ItemHdr *h = g_items[i].h;
  if (h->kind == 2u || !g_items[i].b[0]) return 0;
  ShaderCompileOpts o = base_opts();
  o.flags |= SHADER_OPT_COMPACT_ATTRS;
  if (g_items[i].b[1]) {
    gpuProgram p;
    memset(&p, 0, sizeof p);
    char why[160];
    if (gpuOpen(g_items[i].b[1], h->blob_len[1], &p, why) != GPU_OK) return 0;
    ShaderCompileOpts po = base_opts();
    po.flags = (po.flags & ~SHADER_OPT_NATIVE_BIND) | SHADER_OPT_COMPACT_ATTRS | (dual_source_blend(&h->desc) ? SHADER_OPT_DUAL_SOURCE_BLEND : 0u);
    po.target_uint_mask = h->um;
    po.target_sint_mask = h->sm;
    gpuOptions go;
    shaderBuildGpuOptions(&po, &go);
    char *text = NULL;
    size_t n = 0;
    gpuReflect r;
    memset(&r, 0, sizeof r);
    gpuErr e = gpuTranslateOpts(&p, &go, &text, &n, &r, why);
    free(text);
    gpuClose(&p);
    if (e != GPU_OK) return 0;
    o.extra_attr_mask = r.attr_read_a;
    o.extra_attr_l_mask = r.attr_read_l;
    o.extra_attr_h_mask = r.attr_read_h;
    o.attr_width_a = r.attr_width_a;
  }
  memset(st, 0, sizeof *st);
  st->item = i;
  st->blob = 0;
  st->so = o;
  return 1;
}
static int item_of(uint64_t gh) {
  for (uint32_t i = 0; i < g_nitems; i++)
    if (g_items[i].b[0] && ghash(g_items[i].b[0], g_items[i].h->blob_len[0]) == gh) return (int)i;
  return -1;
}
static int has_site(const Res *r, unsigned path, unsigned fmt, unsigned cnt) {
  for (unsigned k = 0; k < r->nsites; k++)
    if (r->sites[k].path == path && (fmt == 0xffffu || r->sites[k].fmt == fmt) && (cnt == 0u || r->sites[k].cnt == cnt) && !r->sites[k].store) return 1;
  return 0;
}

// AIR of an MSC library (the bitcode wrapper 0x0B17C0DE) through the Metal toolchain's air-opt -S; NULL: no toolchain.
static char *air_text(const uint8_t *lib, size_t n) {
  char tool[1024] = "";
  const char *env = getenv("XN_AIR_OPT");
  if (env && *env) snprintf(tool, sizeof tool, "%s", env);
  else {
    FILE *pp = popen("/bin/ls -d /private/var/run/com.apple.security.cryptexd/mnt/com.apple.MobileAsset.MetalToolchain-*/Metal.xctoolchain/usr/bin/air-opt 2>/dev/null | /usr/bin/head -1", "r");
    if (pp) { if (!fgets(tool, sizeof tool, pp)) tool[0] = 0; pclose(pp); }
    tool[strcspn(tool, "\n")] = 0;
  }
  if (!tool[0] || access(tool, X_OK)) return NULL;
  size_t at = 0;   // the wrapper is not dword aligned inside the metallib
  for (; at + 20u <= n; at++) { uint32_t m; memcpy(&m, lib + at, 4); if (m == 0x0B17C0DEu) break; }
  if (at + 20u > n) { fprintf(stderr, "air_text: no bitcode wrapper in %zu B\n", n); return NULL; }
  uint32_t off, size;
  memcpy(&off, lib + at + 8, 4);
  memcpy(&size, lib + at + 12, 4);
  if (at + off + size > n) return NULL;
  char dir[] = "/tmp/xn_typed_fmt_air_XXXXXX";
  if (!mkdtemp(dir)) return NULL;
  char bc[256], ll[256], cmd[1600];
  snprintf(bc, sizeof bc, "%s/a.bc", dir);
  snprintf(ll, sizeof ll, "%s/a.ll", dir);
  FILE *f = fopen(bc, "wb");
  if (!f) return NULL;
  fwrite(lib + at + off, 1, size, f);
  fclose(f);
  snprintf(cmd, sizeof cmd, "'%s' -S '%s' -o '%s' 2>/dev/null", tool, bc, ll);
  char *t = NULL;
  if (system(cmd) == 0) {
    size_t tn = 0;
    t = (char *)slurp(ll, &tn);
    if (t) { t = realloc(t, tn + 1); t[tn] = 0; }
  }
  unlink(bc);
  unlink(ll);
  rmdir(dir);
  return t;
}
// The 2_10_10_10 field extraction of one packed dword %W: "and i32 %W, 1023", "lshr i32 %W, 10|20" (each followed by
// "and ..., 1023") and "lshr i32 %W, 30". Returns how many dwords show all four.
static unsigned air_2101010_fields(const char *t) {
  unsigned n = 0;
  for (const char *q = t; t && (q = strstr(q, "lshr i32 ")); q++) {
    const char *nm = q + 9, *comma = strchr(nm, ',');
    if (!comma || comma - nm > 60 || strncmp(comma, ", 30\n", 5)) continue;
    char w[64], pat[96];
    snprintf(w, sizeof w, "%.*s", (int)(comma - nm), nm);
    int ok = 1;
    snprintf(pat, sizeof pat, "and i32 %s, 1023\n", w);
    ok &= strstr(t, pat) != NULL;
    snprintf(pat, sizeof pat, "lshr i32 %s, 10\n", w);
    ok &= strstr(t, pat) != NULL;
    snprintf(pat, sizeof pat, "lshr i32 %s, 20\n", w);
    ok &= strstr(t, pat) != NULL;
    n += ok;
  }
  return g_plant == P_NO_AIR_FIELDS ? 0u : n;
}

// The vehicle meshes and the 13 meshes with 2_10_10_10 tangents: MTBUF format 50 sites, through MSC.
static const uint64_t kTangentMeshes[] = {
  0x760d54e01171e71dull, 0x7bf0cb2dc35a1507ull, 0x90f9b8f025e7b4e0ull, 0x0c3798fa2b9c67b4ull, 0x840e647ea69fffe3ull,
};
static void run_named(void) {
  for (size_t i = 0; i < sizeof kTangentMeshes / sizeof kTangentMeshes[0]; i++) {
    uint64_t gh = kTangentMeshes[i];
    int it = item_of(gh);
    Stage st;
    if (it < 0 || !geom_stage((uint32_t)it, &st)) { check(0, "%016llx: not in the worklist", (unsigned long long)gh); continue; }
    Res r;
    lower_stage(g_items[it].b[0], g_items[it].h->blob_len[0], &st.so, 0, &r);
    check(r.ok, "%016llx: MSC refused: %s", (unsigned long long)gh, r.why);
    check(has_site(&r, GPUC2_TB_MTBUF, 50u, 0u), "%016llx: no MTBUF format 50 site", (unsigned long long)gh);
    unsigned fields = 0;
    int air = 0;
    if (r.ok) {
      char *t = air_text(r.r.lib, r.r.bytes);
      air = t != NULL;
      fields = air_2101010_fields(t);
      free(t);
      if (air) check(fields >= 1u, "%016llx: no 2_10_10_10 field extraction in the AIR", (unsigned long long)gh);
    }
    if (!g_quiet)
      printf("  [named] %016llx MS (item %d, l&h pairs %d): %s, mlib %zu B, %u typed sites, AIR 2_10_10_10 dwords %s%u\n",
             (unsigned long long)gh, it, __builtin_popcount(st.so.extra_attr_l_mask & st.so.extra_attr_h_mask),
             r.ok ? "MSC ok" : r.why, r.r.bytes, r.nsites, air ? "" : "(no air-opt) ", fields);
    gpuFree(&r.r);
  }
}

// Every MTBUF format through a real mesh: 7bf0cb2d's tbuffer_load_format_xyzw BUF_FMT_2_10_10_10_UNORM sites patched to format f (0..127) and lowered
// (DXIL; MSC for the extended formats).
static void run_patched(void) {
  int it = item_of(0x7bf0cb2dc35a1507ull);
  Stage st;
  if (it < 0 || !geom_stage((uint32_t)it, &st)) { check(0, "7bf0cb2d: not in the worklist"); return; }
  const uint8_t *blob = g_items[it].b[0];
  size_t len = g_items[it].h->blob_len[0];
  gpuProgram p;
  memset(&p, 0, sizeof p);
  char why[160];
  if (gpuOpen(blob, len, &p, why) != GPU_OK) { check(0, "7bf0cb2d: open %s", why); return; }
  C *c = calloc(1, sizeof *c);
  c->p = &p;
  c->wave64 = !(p.flags & GPU_F_WAVE32);
  c->whole = 1;
  uint32_t at50[16];
  unsigned n50 = 0;
  if (!setjmp(c->fail)) {
    programRead(c);
    for (uint32_t k = 0; k < c->nop; k++)
      if (c->op[k].i.row && c->op[k].i.row->enc == E_MTBUF && instField(&c->op[k].i, 19, 7) == 50u && n50 < 16u &&
          !strcmp(c->op[k].i.row->name, "tbuffer_load_format_xyzw"))
        at50[n50++] = c->op[k].at;
  }
  free(c->op);
  free(c);
  gpuClose(&p);
  check(n50 > 0u, "7bf0cb2d: %u tbuffer_load_format_xyzw format 50 sites", n50);
  if (!n50) return;
  char dxil[128][65];
  int ok[128];
  unsigned msc_ok = 0, msc_n = 0, lowered = 0, refused = 0;
  for (uint32_t f = 0; f < 128u; f++) {
    gpuProgram q;
    memset(&q, 0, sizeof q);
    if (gpuOpen(blob, len, &q, why) != GPU_OK) { check(0, "7bf0cb2d: reopen %s", why); break; }
    uint32_t *code = (uint32_t *)(uintptr_t)q.code;   // gpuOpen's own copy of the code
    for (unsigned k = 0; k < n50; k++) code[at50[k]] = (code[at50[k]] & ~(0x7fu << 19)) | (f << 19);
    DxFmtDesc d;
    int known = dxFmtDescribe(f, &d);
    int changed = !known || d.legacy_mode < 0 || d.num == DXF_USCALED || d.num == DXF_SSCALED || d.nch < 4u;
    Res r;
    lower_prog(&q, &st.so, !changed, &r);   // MSC for the extended formats
    gpuClose(&q);
    ok[f] = r.ok;
    snprintf(dxil[f], sizeof dxil[f], "%s", r.dxil);
    if (changed && known) { msc_n++; msc_ok += r.ok; }
    if (r.ok) lowered++; else refused++;
    int want_ok = known || g_plant == P_FMT78_ACCEPTED;
    check(r.ok == want_ok, "7bf0cb2d patched to format %u: %s (want %s)", f, r.ok ? "lowered" : r.why, want_ok ? "lowered" : "fail closed");
    if (!known) check(!r.ok && strstr(r.why, "MTBUF unsupported fmt") != NULL, "7bf0cb2d format %u: refusal '%s'", f, r.why);
    else check(has_site(&r, GPUC2_TB_MTBUF, f, 4u), "7bf0cb2d format %u: no MTBUF site of that format", f);
    gpuFree(&r.r);
  }
  // No element (0, 30..35, 37..42, 46, 47) lowers to the same zeros whatever the code; distinct lowerings differ.
  for (uint32_t f = 1; f < 78u; f++) {
    DxFmtDesc d;
    dxFmtDescribe(f, &d);
    if (d.layout == DXF_L_NONE) check(!strcmp(dxil[f], dxil[0]), "format %u (no element) lowers unlike format 0", f);
  }
  static const uint32_t kDistinct[] = {0, 36, 43, 44, 45, 48, 49, 50, 51, 52, 53, 54, 55, 3, 4, 58, 59, 56, 60};
  for (size_t a = 0; a < sizeof kDistinct / 4; a++)
    for (size_t b = a + 1; b < sizeof kDistinct / 4; b++)
      check(strcmp(dxil[kDistinct[a]], dxil[kDistinct[b]]) != 0, "formats %u and %u lower identically", kDistinct[a], kDistinct[b]);
  check(msc_ok == msc_n, "MSC: %u / %u changed-format variants converted", msc_ok, msc_n);
  if (!g_quiet)
    printf("  [patched] 7bf0cb2d with its %u xyzw format-50 sites set to each format 0..127: %u lowered, %u failed closed "
           "(> 77); MSC 4.0.4 converted %u / %u variants of the extended formats\n", n50, lowered, refused, msc_ok, msc_n);
}

// --diff BASE NEW
typedef struct { char key[160], st[8], dxil[65], status[8]; Site s[64]; unsigned ns; } Row;
static Row *read_rows(const char *path, unsigned *n) {
  size_t len = 0;
  char *t = (char *)slurp(path, &len);
  if (!t) return NULL;
  t = realloc(t, len + 1);
  t[len] = 0;
  unsigned cap = 8192;
  Row *rows = calloc(cap, sizeof *rows);
  *n = 0;
  for (char *line = strtok(t, "\n"); line; line = strtok(NULL, "\n")) {
    if (line[0] == '#') continue;
    Row r;
    memset(&r, 0, sizeof r);
    char item[32], gh[32];
    if (sscanf(line, "%7s %31s %31s %159s %7s %64s", r.st, item, gh, r.key, r.status, r.dxil) != 6) continue;
    char *bar = strstr(line, " |");
    for (char *q = bar ? bar + 2 : NULL; q && *q;) {
      unsigned a, b, c, d;
      int used = 0;
      if (sscanf(q, " %u:%u:%u:%u%n", &a, &b, &c, &d, &used) != 4) break;
      if (r.ns < 64u) r.s[r.ns++] = (Site){(uint8_t)a, (uint8_t)b, (uint8_t)c, (uint8_t)d};
      q += used;
    }
    if (*n == cap) rows = realloc(rows, (cap *= 2) * sizeof *rows);
    rows[(*n)++] = r;
  }
  free(t);
  return rows;
}
// A site of an extended format: any site whose format comes from a dynamic V#; an MTBUF site whose format the plain table does not decode exactly
// (SCALED, packed, no element, > 77) or that reads a missing w.
static int site_changes(const Site *x) {
  if (x->path == GPUC2_TB_DYN) return 1;
  if (x->path != GPUC2_TB_MTBUF) return 0;
  DxFmtDesc d;
  if (!dxFmtDescribe(x->fmt, &d) || d.layout == DXF_L_NONE || d.legacy_mode < 0 || d.num == DXF_USCALED || d.num == DXF_SSCALED) return 1;
  return !x->store && x->cnt == 4u && d.nch < 4u;
}
static int run_diff(const char *base, const char *neu) {
  unsigned nb = 0, nn = 0;
  Row *b = read_rows(base, &nb), *n = read_rows(neu, &nn);
  if (!b || !n) return 2;
  check(nb == nn, "diff: %u base stages, %u new", nb, nn);
  unsigned same = 0, changed_ok = 0, changed_bad = 0, unchanged_bad = 0, ref_both = 0, missing = 0, status = 0;
  unsigned by_path[2] = {0, 0};
  for (unsigned i = 0; i < nn; i++) {
    const Row *r = &n[i], *o = NULL;
    for (unsigned j = 0; j < nb && !o; j++) if (!strcmp(b[j].key, r->key)) o = &b[j];
    if (!o) { missing++; continue; }
    int aff = 0, dyn = 0;
    for (unsigned k = 0; k < r->ns; k++) { aff |= site_changes(&r->s[k]); dyn |= r->s[k].path == GPUC2_TB_DYN; }
    for (unsigned k = 0; k < o->ns && !aff; k++) aff |= site_changes(&o->s[k]);
    int changed = strcmp(r->status, o->status) || strcmp(r->dxil, o->dxil);
    status += strcmp(r->status, o->status) != 0;
    if (!strcmp(r->status, "REF") && !strcmp(o->status, "REF")) { ref_both++; continue; }
    if (changed && aff) { changed_ok++; by_path[dyn]++; }
    else if (changed) { changed_bad++; if (!g_quiet) fprintf(stderr, "  unexpected change: %s %s\n", r->st, r->key); }
    else if (aff) { unchanged_bad++; if (!g_quiet) fprintf(stderr, "  affected but unchanged: %s %s\n", r->st, r->key); }
    else same++;
  }
  if (g_plant == P_DIFF_EXTRA) changed_ok++;
  check(missing == 0u, "diff: %u stages missing from BASE", missing);
  check(changed_bad == 0u, "diff: %u stages changed without an extended format", changed_bad);
  check(unchanged_bad == 0u, "diff: %u stages with an extended format did not change", unchanged_bad);
  check(changed_ok == by_path[0] + by_path[1], "diff: %u changed, %u + %u by path", changed_ok, by_path[0], by_path[1]);
  check(status == 0u, "diff: %u stages changed status (lowered <-> refused)", status);
  if (!g_quiet)
    printf("  [diff] %u stages: %u byte-identical DXIL, %u changed (all hold an extended format: %u dynamic V#, %u MTBUF only), "
           "%u refused in both, %u status changes, %u unexpected changes, %u affected-unchanged\n",
           nn, same, changed_ok, by_path[1], by_path[0], ref_both, status, changed_bad, unchanged_bad);
  free(b);
  free(n);
  return g_fail ? 1 : 0;
}

// --census: reachable typed-buffer ops of every unique blob (gpuc programRead: the instructions the compiler reads).
static int run_census(void) {
  unsigned nblob = 0, with_t = 0, with_f = 0, fmt_n[2][128] = {{0}};
  typedef struct { char name[40]; unsigned n; } Cnt;
  Cnt ops[64];
  unsigned nops = 0;
  char (*seen)[65] = calloc(3u * g_nitems + 1u, 65);
  unsigned nseen = 0;
  for (uint32_t i = 0; i < g_nitems; i++) {
    for (unsigned b = 0; b < 3u; b++) {
      if (!g_items[i].b[b]) continue;
      char sha[65];
      sha_hex(g_items[i].b[b], g_items[i].h->blob_len[b], sha);
      unsigned dup = 0;
      for (unsigned j = 0; j < nseen && !dup; j++) dup = !strcmp(seen[j], sha);
      if (dup) continue;
      memcpy(seen[nseen++], sha, 65);
      nblob++;
      gpuProgram p;
      memset(&p, 0, sizeof p);
      char why[160];
      if (gpuOpen(g_items[i].b[b], g_items[i].h->blob_len[b], &p, why) != GPU_OK) continue;
      C *c = calloc(1, sizeof *c);
      c->p = &p;
      c->wave64 = !(p.flags & GPU_F_WAVE32);
      c->whole = 1;
      int t = 0, f = 0;
      if (!setjmp(c->fail)) {
        programRead(c);
        for (uint32_t k = 0; k < c->nop; k++) {
          const Inst *ip = &c->op[k].i;
          if (!ip->row || !strstr(ip->row->name, "buffer_") || !strstr(ip->row->name, "_format")) continue;
          unsigned j = 0;
          while (j < nops && strcmp(ops[j].name, ip->row->name)) j++;
          if (j == nops && nops < 64u) { snprintf(ops[nops].name, sizeof ops[0].name, "%s", ip->row->name); ops[nops++].n = 0; }
          if (j < 64u) ops[j].n++;
          if (ip->row->enc == E_MTBUF) { t = 1; fmt_n[strstr(ip->row->name, "store") != NULL][instField(ip, 19, 7)]++; }
          else f = 1;
        }
      }
      free(c->op);
      free(c);
      gpuClose(&p);
      with_t += t;
      with_f += f;
    }
  }
  printf("# census: %u items, %u unique blobs, %u with tbuffer_*_format, %u with buffer_*_format\n", g_nitems, nblob, with_t, with_f);
  for (unsigned j = 0; j < nops; j++) printf("op %-32s %u\n", ops[j].name, ops[j].n);
  for (unsigned st = 0; st < 2u; st++)
    for (unsigned f = 0; f < 128u; f++)
      if (fmt_n[st][f]) printf("mtbuf %s format %u: %u\n", st ? "store" : "load", f, fmt_n[st][f]);
  free(seen);
  return 0;
}

static void env_setup(void) {
  setenv("XNATIVE_GPUC2", "1", 1);
  setenv("XNATIVE_MSC_CS", "1", 1);
  setenv("XNATIVE_MSC_PS", "1", 1);
  setenv("XNATIVE_MSC_MESH", "1", 1);
  setenv("XNATIVE_MSC_VS", "1", 1);
  static char cdir[] = "/tmp/xn_typed_fmt_dxil_XXXXXX";
  if (mkdtemp(cdir)) setenv("XNATIVE_CACHE_DIR", cdir, 1);
  gpuc2DxilTypedTap = tap_site;
  gpuc2DxilBlobTap = tap_blob;
}

static int run_checks(int corpus, const char *diff_base, const char *diff_new) {
  run_model();
  run_model_dyn();
  if (corpus) { run_named(); run_patched(); }
  if (diff_base) run_diff(diff_base, diff_new);
  return g_fail ? 1 : 0;
}

int main(int argc, char **argv) {
  const char *corpus = NULL, *stages = NULL, *keys = NULL, *mlib = NULL, *mlib_out = NULL, *db = NULL, *dn = NULL;
  int msc = 0, neg = 0, census = 0;
  for (int i = 1; i < argc; i++) {
    if (!strcmp(argv[i], "--corpus") && i + 1 < argc) corpus = argv[++i];
    else if (!strcmp(argv[i], "--stages") && i + 1 < argc) stages = argv[++i];
    else if (!strcmp(argv[i], "--msc")) msc = 1;
    else if (!strcmp(argv[i], "--neg")) neg = 1;
    else if (!strcmp(argv[i], "--census")) census = 1;
    else if (!strcmp(argv[i], "--keys") && i + 1 < argc) keys = argv[++i];
    else if (!strcmp(argv[i], "--mlib") && i + 2 < argc) { mlib = argv[++i]; mlib_out = argv[++i]; }
    else if (!strcmp(argv[i], "--diff") && i + 2 < argc) { db = argv[++i]; dn = argv[++i]; }
    else {
      fprintf(stderr, "usage: %s [--corpus WORKLIST [--stages OUT [--msc] [--keys FILE] | --mlib GHASH OUT | --census]] "
                      "[--diff BASE NEW] [--neg]\n", argv[0]);
      return 2;
    }
  }
  env_setup();
  if (corpus && !load_items(corpus)) { fprintf(stderr, "test_typed_fmt_dxil: cannot read %s\n", corpus); return 2; }
  if (census) return corpus ? run_census() : 2;
  if (mlib) return run_mlib(mlib, mlib_out);
  if (stages) return run_stages(stages, msc, keys);
  if (!neg) {
    int rc = run_checks(corpus != NULL, db, dn);
    printf("test_typed_fmt_dxil: %s (%d checks, %d failed)\n", rc ? "FAIL" : "ok", g_checks, g_fail);
    return rc;
  }
  unsigned caught = 0, plants = 0;
  g_quiet = 1;
  for (g_plant = 1; g_plant < P_N; g_plant++) {
    if (g_plant == P_NO_AIR_FIELDS && !corpus) continue;
    if (g_plant == P_DIFF_EXTRA && !db) continue;
    g_fail = 0;
    g_checks = 0;
    // The plants of the corpus checks need only those checks; the model plants only the model.
    if (g_plant == P_NO_AIR_FIELDS) run_named();
    else if (g_plant == P_FMT78_ACCEPTED && corpus) run_patched();
    else if (g_plant == P_DIFF_EXTRA) run_diff(db, dn);
    else { run_model(); run_model_dyn(); }
    plants++;
    if (g_fail) caught++;
    else printf("  plant %d NOT caught\n", g_plant);
  }
  printf("typed_fmt_dxil --neg: %s %u/%u wrong expectations failed\n", caught == plants ? "ALL" : "ONLY", caught, plants);
  return caught == plants ? 1 : 0;
}
