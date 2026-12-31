// gpuc2 clean typed Metal 4 MSL emitter.
// Emits compact inline constant-cache CB/View/SMEM fast paths, structured control flow
// (if/else/while on reducible CFGs, switch fallback on irreducible CFGs), and typed SSA values.
#include "shader.h"
#include "v2.h"
#include "tables2.h"
#include "shader.h"
#include <ctype.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char v2XlateHelpers[] =
  "__attribute__((always_inline)) static inline ulong v2_xlate_va(ulong t, constant gpuEnv &env) {\n"
  "  t &= 0xfffffffffful;\n"
  "  uint lo = uint(t);\n"
  "  bool is_samp = (env.addr_hi[1] != 0u) & (env.pad1 != 0u) & (lo >= env.pad1) & ((lo - env.pad1) < 0x10000u);\n"
  "  uint hi = is_samp ? env.addr_hi[1] : env.addr_hi[0];\n"
  "  t |= ((uint(t >> 30) < 4u) && (t >= 0x1000ul)) ? (ulong(hi) << 32) : 0ul;\n"
  "  return t + ((constant ulong *)env.window)[uint(t >> 30)];\n"
  "}\n"
  "__attribute__((always_inline)) static inline ulong v2_xlate_d32(uint lo, constant gpuEnv &env) {\n"
  "  ulong t = ulong(lo);\n"
  "  bool is_samp = (env.addr_hi[1] != 0u) & (env.pad1 != 0u) & (lo >= env.pad1) & ((lo - env.pad1) < 0x10000u);\n"
  "  uint hi = is_samp ? env.addr_hi[1] : env.addr_hi[0];\n"
  "  t |= (lo >= 0x1000u) ? (ulong(hi) << 32) : 0ul;\n"
  "  return t + ((constant ulong *)env.window)[uint(t >> 30)];\n"
  "}\n";

static const char v2CbHelpers[] =
  "static constant uint v2_zero4_[4] = {0u, 0u, 0u, 0u};\n"
  "struct V2CB_c { constant uint *p; uint lim_dw; };\n"
  "struct V2CB_d { const device uint *p; uint lim_dw; };\n"
  "V2_CB_ATTR V2CB_c v2_load_cb_c(uint4 d, constant gpuEnv &env) {\n"
  "  ulong va = as_type<ulong>(uint2(d.x, d.y & 0xffffu)) & ~3ul;\n"
  "  uint stride = (d.y >> 16) & 0x3fffu;\n"
  "  ulong sz = stride ? (ulong(d.z) * ulong(stride)) : ulong(d.z);\n"
  "  uint lim_dw = uint(min(sz >> 2, 0x40000004ul));\n"
  "  V2CB_c cb; cb.p = (constant uint *)(v2_xlate_va(va, env) & ~3ul); cb.lim_dw = lim_dw; return cb;\n"
  "}\n"
  "V2_CB_ATTR V2CB_d v2_load_cb_d(uint4 d, constant gpuEnv &env) {\n"
  "  ulong va = as_type<ulong>(uint2(d.x, d.y & 0xffffu)) & ~3ul;\n"
  "  uint stride = (d.y >> 16) & 0x3fffu;\n"
  "  ulong sz = stride ? (ulong(d.z) * ulong(stride)) : ulong(d.z);\n"
  "  uint lim_dw = uint(min(sz >> 2, 0x40000004ul));\n"
  "  V2CB_d cb; cb.p = (const device uint *)(v2_xlate_va(va, env) & ~3ul); cb.lim_dw = lim_dw; return cb;\n"
  "}\n"
  "#ifdef V2_READ_IN_CHECK\n"
  "V2_CBLD_ATTR uint v2_cb1_c(V2CB_c cb, uint o) {\n"
  "  uint oi = o >> 2; if (oi < cb.lim_dw) return cb.p[oi];\n"
  "  return 0u;\n"
  "}\n"
  "V2_CBLD_ATTR uint2 v2_cb2_c(V2CB_c cb, uint o) {\n"
  "  uint oi = o >> 2; uint rem = (oi < cb.lim_dw) ? (cb.lim_dw - oi) : 0u;\n"
  "  if (rem >= 1u) { constant uint *q = cb.p + oi; return select(uint2(0u), uint2(q[0], q[1]), bool2(true, rem >= 2u)); }\n"
  "  return uint2(0u);\n"
  "}\n"
  "V2_CBLD_ATTR uint4 v2_cb4_c(V2CB_c cb, uint o) {\n"
  "  uint oi = o >> 2; uint rem = (oi < cb.lim_dw) ? (cb.lim_dw - oi) : 0u;\n"
  "  if (rem >= 1u) { constant uint *q = cb.p + oi; return select(uint4(0u), uint4(q[0], q[1], q[2], q[3]), bool4(true, rem >= 2u, rem >= 3u, rem >= 4u)); }\n"
  "  return uint4(0u);\n"
  "}\n"
  "#else\n"
  "V2_CBLD_ATTR uint v2_cb1_c(V2CB_c cb, uint o) {\n"
  "  uint oi = o >> 2; return *(oi < cb.lim_dw ? (cb.p + oi) : v2_zero4_);\n"
  "}\n"
  "V2_CBLD_ATTR uint2 v2_cb2_c(V2CB_c cb, uint o) {\n"
  "  uint oi = o >> 2; uint rem = (oi < cb.lim_dw) ? (cb.lim_dw - oi) : 0u;\n"
  "  constant uint *q = (rem >= 1u) ? (cb.p + oi) : v2_zero4_;\n"
  "  return select(uint2(0u), uint2(q[0], q[1]), bool2(rem >= 1u, rem >= 2u));\n"
  "}\n"
  "V2_CBLD_ATTR uint4 v2_cb4_c(V2CB_c cb, uint o) {\n"
  "  uint oi = o >> 2; uint rem = (oi < cb.lim_dw) ? (cb.lim_dw - oi) : 0u;\n"
  "  constant uint *q = (rem >= 1u) ? (cb.p + oi) : v2_zero4_;\n"
  "  return select(uint4(0u), uint4(q[0], q[1], q[2], q[3]), bool4(rem >= 1u, rem >= 2u, rem >= 3u, rem >= 4u));\n"
  "}\n"
  "#endif\n"
  "V2_CBLD_ATTR uint v2_cb1_d(V2CB_d cb, uint o) {\n"
  "  uint oi = o >> 2; return (oi < cb.lim_dw) ? cb.p[oi] : 0u;\n"
  "}\n"
  "V2_CBLD_ATTR uint2 v2_cb2_d(V2CB_d cb, uint o) {\n"
  "  uint oi = o >> 2; uint rem = (oi < cb.lim_dw) ? (cb.lim_dw - oi) : 0u;\n"
  "  if (__builtin_expect(rem >= 2u, 1)) { const device uint *q = cb.p + oi; return uint2(q[0], q[1]); }\n"
  "  return (rem >= 1u) ? uint2(cb.p[oi], 0u) : uint2(0u);\n"
  "}\n"
  "V2_CBLD_ATTR uint4 v2_cb4_d(V2CB_d cb, uint o) {\n"
  "  uint oi = o >> 2; uint rem = (oi < cb.lim_dw) ? (cb.lim_dw - oi) : 0u;\n"
  "  if (__builtin_expect(rem >= 4u, 1)) { const device uint *q = cb.p + oi; return uint4(q[0], q[1], q[2], q[3]); }\n"
  "  if (__builtin_expect(rem >= 1u, 0)) {\n"
  "    const device uint *q = cb.p + oi;\n"
  "    return uint4(q[0], rem >= 2u ? q[1] : 0u, rem >= 3u ? q[2] : 0u, 0u);\n"
  "  }\n"
  "  return uint4(0u);\n"
  "}\n";

static const char v2GloadHelpers[] =
  "V2_GLD_ATTR uint v2_gload1(ulong a, constant gpuEnv &env) {\n"
  "  a &= ~3ul;\n"
  "#ifdef CODE\n"
  "  if (__builtin_expect(((a >> 40) & 0xfful) == 0xc5ul, 0)) return (uint(a) >> 2 < CODE ? code_[uint(a) >> 2] : 0u);\n"
  "#endif\n"
  "  return *(const device uint *)v2_xlate_va(a, env);\n"
  "}\n"
  "V2_GLD_ATTR uint2 v2_gload2(ulong a, constant gpuEnv &env) {\n"
  "  a &= ~3ul;\n"
  "#ifdef CODE\n"
  "  if (__builtin_expect(((a >> 40) & 0xfful) == 0xc5ul, 0)) return uint2(v2_gload1(a, env), v2_gload1(a + 4ul, env));\n"
  "#endif\n"
  "  const device uint *p = (const device uint *)v2_xlate_va(a, env);\n"
  "  return uint2(p[0], p[1]);\n"
  "}\n"
  "V2_GLD_ATTR uint3 v2_gload3(ulong a, constant gpuEnv &env) {\n"
  "  a &= ~3ul;\n"
  "#ifdef CODE\n"
  "  if (__builtin_expect(((a >> 40) & 0xfful) == 0xc5ul, 0)) return uint3(v2_gload1(a, env), v2_gload1(a + 4ul, env), v2_gload1(a + 8ul, env));\n"
  "#endif\n"
  "  const device uint *p = (const device uint *)v2_xlate_va(a, env);\n"
  "  return uint3(p[0], p[1], p[2]);\n"
  "}\n"
  "V2_GLD_ATTR uint4 v2_gload4(ulong a, constant gpuEnv &env) {\n"
  "  a &= ~3ul;\n"
  "#ifdef CODE\n"
  "  if (__builtin_expect(((a >> 40) & 0xfful) == 0xc5ul, 0)) return uint4(v2_gload1(a, env), v2_gload1(a + 4ul, env), v2_gload1(a + 8ul, env), v2_gload1(a + 12ul, env));\n"
  "#endif\n"
  "  const device uint *p = (const device uint *)v2_xlate_va(a, env);\n"
  "  return uint4(p[0], p[1], p[2], p[3]);\n"
  "}\n"
  "V2_GLD_ATTR uint v2_gload1_u(ulong a, constant gpuEnv &env) {\n"
  "  a = G_UNIF64(a) & ~3ul;\n"
  "#ifdef CODE\n"
  "  if (__builtin_expect(((a >> 40) & 0xfful) == 0xc5ul, 0)) return (uint(a) >> 2 < CODE ? code_[uint(a) >> 2] : 0u);\n"
  "#endif\n"
  "  return *(SLOAD_UPTR)v2_xlate_va(a, env);\n"
  "}\n"
  "V2_GLD_ATTR uint2 v2_gload2_u(ulong a, constant gpuEnv &env) {\n"
  "  a = G_UNIF64(a) & ~3ul;\n"
  "#ifdef CODE\n"
  "  if (__builtin_expect(((a >> 40) & 0xfful) == 0xc5ul, 0)) return uint2(v2_gload1_u(a, env), v2_gload1_u(a + 4ul, env));\n"
  "#endif\n"
  "  SLOAD_UPTR p = (SLOAD_UPTR)v2_xlate_va(a, env);\n"
  "  return uint2(p[0], p[1]);\n"
  "}\n"
  "V2_GLD_ATTR uint4 v2_gload4_u(ulong a, constant gpuEnv &env) {\n"
  "  a = G_UNIF64(a) & ~3ul;\n"
  "#ifdef CODE\n"
  "  if (__builtin_expect(((a >> 40) & 0xfful) == 0xc5ul, 0)) return uint4(v2_gload1_u(a, env), v2_gload1_u(a + 4ul, env), v2_gload1_u(a + 8ul, env), v2_gload1_u(a + 12ul, env));\n"
  "#endif\n"
  "  SLOAD_UPTR p = (SLOAD_UPTR)v2_xlate_va(a, env);\n"
  "  return uint4(p[0], p[1], p[2], p[3]);\n"
  "}\n";

static const char v2WbHelpers[] =
  "__attribute__((noinline, pure)) static WinBase v2_winbase_slow(ulong base, constant gpuEnv &w) {\n"
  "  return g_winbase(base, w);\n"
  "}\n"
  "V2_CB_ATTR WinBase v2_winbase_u(ulong base, constant gpuEnv &w) {\n"
  "  base = G_UNIF64(base);\n"
  "  ulong m = base & 0xfffffffffful;\n"
  "  uint band = uint(m >> 30);\n"
  "#ifdef CODE\n"
  "  bool ok = ((base >> 40) & 0xfful) != 0xc5ul && (band - 512u) < 508u;\n"
  "#else\n"
  "  bool ok = (band - 512u) < 508u;\n"
  "#endif\n"
  "  if (__builtin_expect(ok, 1)) {\n"
  "    ulong host = m + ((constant ulong *)w.window)[band];\n"
  "    ulong rem = 0xff00000000ul - m;\n"
  "    uint lim = rem >= 0x7fffff40ul ? 0x7fffff00u : (rem > 64ul ? uint(rem - 64ul) : 0u);\n"
  "    return WinBase{base, host, lim, lim};\n"
  "  }\n"
  "  return v2_winbase_slow(base, w);\n"
  "}\n"
  "__attribute__((always_inline)) static inline uint v2_wb1_hu(thread const WinBase &wb, uint off) {\n"
  "  return ((SLOAD_UPTR)(wb.host & ~3ul))[off >> 2];\n"
  "}\n"
  "__attribute__((always_inline)) static inline uint2 v2_wb2_hu(thread const WinBase &wb, uint off) {\n"
  "  SLOAD_UPTR p = ((SLOAD_UPTR)(wb.host & ~3ul)) + (off >> 2);\n"
  "  return uint2(p[0], p[1]);\n"
  "}\n"
  "__attribute__((always_inline)) static inline uint4 v2_wb4_hu(thread const WinBase &wb, uint off) {\n"
  "  SLOAD_UPTR p = ((SLOAD_UPTR)(wb.host & ~3ul)) + (off >> 2);\n"
  "  return uint4(p[0], p[1], p[2], p[3]);\n"
  "}\n"
  "XN_AI SLOAD_ATTR uint v2_wb1_dyn(thread const WinBase &wb, ulong off, constant gpuEnv &env) {\n"
  "  off = G_UNIF64(off);\n"
  "#ifdef CODE\n"
  "  if (__builtin_expect(off >= ulong(wb.limit) && (((wb.base + off) >> 40) & 0xfful) == 0xc5ul, 0)) {\n"
  "    uint ci = uint((wb.base + off) & ~3ul) >> 2; return ci < CODE ? code_[ci] : 0u;\n"
  "  }\n"
  "#endif\n"
  "  ulong p = __builtin_expect(off < ulong(wb.limit), 1) ? ((wb.host + off) & ~3ul) : v2_xlate_va((wb.base + off) & ~3ul, env);\n"
  "  return *(SLOAD_UPTR)p;\n"
  "}\n"
  "XN_AI SLOAD_ATTR uint2 v2_wb2_dyn(thread const WinBase &wb, ulong off, constant gpuEnv &env) {\n"
  "  off = G_UNIF64(off);\n"
  "#ifdef CODE\n"
  "  if (__builtin_expect(off >= ulong(wb.limit) && (((wb.base + off) >> 40) & 0xfful) == 0xc5ul, 0)) {\n"
  "    uint ci = uint((wb.base + off) & ~3ul) >> 2;\n"
  "    return uint2(ci < CODE ? code_[ci] : 0u, ci + 1u < CODE ? code_[ci + 1u] : 0u);\n"
  "  }\n"
  "#endif\n"
  "  SLOAD_UPTR p = (SLOAD_UPTR)(__builtin_expect(off < ulong(wb.limit), 1) ? ((wb.host + off) & ~3ul) : v2_xlate_va((wb.base + off) & ~3ul, env));\n"
  "  return uint2(p[0], p[1]);\n"
  "}\n"
  "XN_AI SLOAD_ATTR uint4 v2_wb4_dyn(thread const WinBase &wb, ulong off, constant gpuEnv &env) {\n"
  "  off = G_UNIF64(off);\n"
  "#ifdef CODE\n"
  "  if (__builtin_expect(off >= ulong(wb.limit) && (((wb.base + off) >> 40) & 0xfful) == 0xc5ul, 0)) {\n"
  "    uint ci = uint((wb.base + off) & ~3ul) >> 2;\n"
  "    return uint4(ci < CODE ? code_[ci] : 0u, ci + 1u < CODE ? code_[ci + 1u] : 0u,\n"
  "                 ci + 2u < CODE ? code_[ci + 2u] : 0u, ci + 3u < CODE ? code_[ci + 3u] : 0u);\n"
  "  }\n"
  "#endif\n"
  "  SLOAD_UPTR p = (SLOAD_UPTR)(__builtin_expect(off < ulong(wb.limit), 1) ? ((wb.host + off) & ~3ul) : v2_xlate_va((wb.base + off) & ~3ul, env));\n"
  "  return uint4(p[0], p[1], p[2], p[3]);\n"
  "}\n";

static const char v2BloadSlowHelpers[] =
  "__attribute__((noinline, pure)) static uint v2_bload1_slow(uint4 d, uint idx, uint off, uint soff, uint lane, constant gpuEnv &env) {\n"
  "  return g_load(g_buf_in(d, idx, off, soff, lane), 0u, env);\n"
  "}\n"
  "__attribute__((noinline, pure)) static uint2 v2_bload2_slow(uint4 d, uint idx, uint off, uint soff, uint lane, constant gpuEnv &env) {\n"
  "  return g_load_x2(g_buf_in(d, idx, off, soff, lane), env);\n"
  "}\n"
  "__attribute__((noinline, pure)) static uint3 v2_bload3_slow(uint4 d, uint idx, uint off, uint soff, uint lane, constant gpuEnv &env) {\n"
  "  return g_load_x3(g_buf_in(d, idx, off, soff, lane), env);\n"
  "}\n"
  "__attribute__((noinline, pure)) static uint4 v2_bload4_slow(uint4 d, uint idx, uint off, uint soff, uint lane, constant gpuEnv &env) {\n"
  "  return g_load_x4(g_buf_in(d, idx, off, soff, lane), env);\n"
  "}\n";

static const char v2BdCoreHelpers[] =
  "struct V2BD { uint4 d; ulong host; uint stride, fast_cnt, fast_olim; };\n"
  "V2_BD_ATTR V2BD v2_load_bd(uint4 d, constant gpuEnv &env) {\n"
  "  V2BD bd; bd.d = d;\n"
  "  ulong base = as_type<ulong>(uint2(d.x, d.y & 0xffffu));\n"
  "  bd.stride = (d.y >> 16) & 0x3fffu;\n"
  "  ulong sz = bd.stride ? ulong(bd.stride) * ulong(d.z) : ulong(d.z);\n"
  "  uint oob = (d.w >> 28) & 3u, swiz = d.y >> 31, add_lane = (d.w >> 23) & 1u;\n"
  "  ulong m = base & 0xfffffffffful; uint band = uint(m >> 30);\n"
  "#ifdef CODE\n"
  "  bool ok = ((base >> 40) & 0xfful) != 0xc5ul && (band - 512u) < 508u;\n"
  "#else\n"
  "  bool ok = (band - 512u) < 508u;\n"
  "#endif\n"
  "  if (__builtin_expect(ok, 1)) {\n"
  "    bd.host = m + ((constant ulong *)env.window)[band];\n"
  "    ulong rem = 0xff00000000ul - m;\n"
  "    uint lim = rem >= 0x7fffff40ul ? 0x7fffff00u : (rem > 64ul ? uint(rem - 64ul) : 0u);\n"
  "    uint flim = uint(sz < ulong(lim) ? sz : ulong(lim));\n"
  "    bool lin = (swiz == 0u && add_lane == 0u && sz <= ulong(lim));\n"
  "    bd.fast_cnt = (lin && (oob == 0u || oob == 1u)) ? d.z : 0u;\n"
  "    if (bd.fast_cnt != 0u) {\n"
  "      if (oob == 0u) bd.fast_olim = (bd.stride + 3u) & ~3u;\n"
  "      else { ulong sl = ulong(lim) - sz + ulong(bd.stride); bd.fast_olim = sl > 0x7ffffffful ? 0x7fffffffu : uint(sl); }\n"
  "    } else {\n"
  "      bd.fast_olim = (swiz == 0u && add_lane == 0u && oob == 3u && bd.stride == 0u) ? flim : 0u;\n"
  "    }\n"
  "  } else {\n"
  "    bd.host = 0ul; bd.fast_cnt = 0u; bd.fast_olim = 0u;\n"
  "  }\n"
  "  return bd;\n"
  "}\n";

static const char v2BdLoadHelpers[] =
  "V2_BDLD_ATTR uint v2_bd_load1(thread const V2BD &bd, uint i, uint o, uint s, uint l, constant gpuEnv &env) {\n"
  "  if (__builtin_expect(i < bd.fast_cnt && ulong(o) + 4ul <= ulong(bd.fast_olim) && s == 0u, 1)) {\n"
  "    ulong rel = ulong(i) * ulong(bd.stride) + ulong(o);\n"
  "    return ((const device uint *)(bd.host & ~3ul))[(uint(rel) + (uint(bd.host) & 3u)) >> 2];\n"
  "  }\n"
  "  return v2_bload1_slow(bd.d, i, o, s, l, env);\n"
  "}\n"
  "V2_BDLD_ATTR uint2 v2_bd_load2(thread const V2BD &bd, uint i, uint o, uint s, uint l, constant gpuEnv &env) {\n"
  "  if (__builtin_expect(i < bd.fast_cnt && ulong(o) + 8ul <= ulong(bd.fast_olim) && s == 0u, 1)) {\n"
  "    ulong rel = ulong(i) * ulong(bd.stride) + ulong(o);\n"
  "    const device uint *p = ((const device uint *)(bd.host & ~3ul)) + ((uint(rel) + (uint(bd.host) & 3u)) >> 2);\n"
  "    return uint2(p[0], p[1]);\n"
  "  }\n"
  "  return v2_bload2_slow(bd.d, i, o, s, l, env);\n"
  "}\n"
  "V2_BDLD_ATTR uint3 v2_bd_load3(thread const V2BD &bd, uint i, uint o, uint s, uint l, constant gpuEnv &env) {\n"
  "  if (__builtin_expect(i < bd.fast_cnt && ulong(o) + 12ul <= ulong(bd.fast_olim) && s == 0u, 1)) {\n"
  "    ulong rel = ulong(i) * ulong(bd.stride) + ulong(o);\n"
  "    const device uint *p = ((const device uint *)(bd.host & ~3ul)) + ((uint(rel) + (uint(bd.host) & 3u)) >> 2);\n"
  "    return uint3(p[0], p[1], p[2]);\n"
  "  }\n"
  "  return v2_bload3_slow(bd.d, i, o, s, l, env);\n"
  "}\n"
  "V2_BDLD_ATTR uint4 v2_bd_load4(thread const V2BD &bd, uint i, uint o, uint s, uint l, constant gpuEnv &env) {\n"
  "  if (__builtin_expect(i < bd.fast_cnt && ulong(o) + 16ul <= ulong(bd.fast_olim) && s == 0u, 1)) {\n"
  "    ulong rel = ulong(i) * ulong(bd.stride) + ulong(o);\n"
  "    const device uint *p = ((const device uint *)(bd.host & ~3ul)) + ((uint(rel) + (uint(bd.host) & 3u)) >> 2);\n"
  "    return uint4(p[0], p[1], p[2], p[3]);\n"
  "  }\n"
  "  return v2_bload4_slow(bd.d, i, o, s, l, env);\n"
  "}\n"
  "V2_BDLD_ATTR uint v2_bd_load1_0(thread const V2BD &bd, uint o, uint s, uint l, constant gpuEnv &env) {\n"
  "  if (__builtin_expect((bd.fast_cnt == 0u || s == 0u) && ulong(s) + ulong(o) + 4ul <= ulong(bd.fast_olim), 1)) {\n"
  "    return ((const device uint *)(bd.host & ~3ul))[(s + o + (uint(bd.host) & 3u)) >> 2];\n"
  "  }\n"
  "  return v2_bload1_slow(bd.d, 0u, o, s, l, env);\n"
  "}\n"
  "V2_BDLD_ATTR uint2 v2_bd_load2_0(thread const V2BD &bd, uint o, uint s, uint l, constant gpuEnv &env) {\n"
  "  if (__builtin_expect((bd.fast_cnt == 0u || s == 0u) && ulong(s) + ulong(o) + 8ul <= ulong(bd.fast_olim), 1)) {\n"
  "    const device uint *p = ((const device uint *)(bd.host & ~3ul)) + ((s + o + (uint(bd.host) & 3u)) >> 2);\n"
  "    return uint2(p[0], p[1]);\n"
  "  }\n"
  "  return v2_bload2_slow(bd.d, 0u, o, s, l, env);\n"
  "}\n"
  "V2_BDLD_ATTR uint3 v2_bd_load3_0(thread const V2BD &bd, uint o, uint s, uint l, constant gpuEnv &env) {\n"
  "  if (__builtin_expect((bd.fast_cnt == 0u || s == 0u) && ulong(s) + ulong(o) + 12ul <= ulong(bd.fast_olim), 1)) {\n"
  "    const device uint *p = ((const device uint *)(bd.host & ~3ul)) + ((s + o + (uint(bd.host) & 3u)) >> 2);\n"
  "    return uint3(p[0], p[1], p[2]);\n"
  "  }\n"
  "  return v2_bload3_slow(bd.d, 0u, o, s, l, env);\n"
  "}\n"
  "V2_BDLD_ATTR uint4 v2_bd_load4_0(thread const V2BD &bd, uint o, uint s, uint l, constant gpuEnv &env) {\n"
  "  if (__builtin_expect((bd.fast_cnt == 0u || s == 0u) && ulong(s) + ulong(o) + 16ul <= ulong(bd.fast_olim), 1)) {\n"
  "    const device uint *p = ((const device uint *)(bd.host & ~3ul)) + ((s + o + (uint(bd.host) & 3u)) >> 2);\n"
  "    return uint4(p[0], p[1], p[2], p[3]);\n"
  "  }\n"
  "  return v2_bload4_slow(bd.d, 0u, o, s, l, env);\n"
  "}\n";

static const char v2BdStoreHelpers[] =
  "__attribute__((noinline)) static void v2_bstore1_slow(uint4 d, uint idx, uint off, uint soff, uint lane, uint val, constant gpuEnv &env) {\n"
  "  g_storew(g_buf_in(d, idx, off, soff, lane), 0u, val, env);\n"
  "}\n"
  "__attribute__((noinline)) static void v2_bstore2_slow(uint4 d, uint idx, uint off, uint soff, uint lane, uint2 val, constant gpuEnv &env) {\n"
  "  g_storew_x2(g_buf_in(d, idx, off, soff, lane), val, env);\n"
  "}\n"
  "__attribute__((noinline)) static void v2_bstore3_slow(uint4 d, uint idx, uint off, uint soff, uint lane, uint3 val, constant gpuEnv &env) {\n"
  "  g_storew_x3(g_buf_in(d, idx, off, soff, lane), val, env);\n"
  "}\n"
  "__attribute__((noinline)) static void v2_bstore4_slow(uint4 d, uint idx, uint off, uint soff, uint lane, uint4 val, constant gpuEnv &env) {\n"
  "  g_storew_x4(g_buf_in(d, idx, off, soff, lane), val, env);\n"
  "}\n"
  "V2_BDLD_ATTR void v2_bd_store1(thread const V2BD &bd, uint i, uint o, uint s, uint l, uint v, constant gpuEnv &env) {\n"
  "  if (__builtin_expect(i < bd.fast_cnt && ulong(o) + 4ul <= ulong(bd.fast_olim) && s == 0u, 1)) {\n"
  "    ulong rel = ulong(i) * ulong(bd.stride) + ulong(o);\n"
  "    ((device uint *)(bd.host & ~3ul))[(uint(rel) + (uint(bd.host) & 3u)) >> 2] = v;\n"
  "    return;\n"
  "  }\n"
  "  if (__builtin_expect(bd.fast_cnt != 0u && i >= bd.fast_cnt, 1)) return;\n"
  "  v2_bstore1_slow(bd.d, i, o, s, l, v, env);\n"
  "}\n"
  "V2_BDLD_ATTR void v2_bd_store2(thread const V2BD &bd, uint i, uint o, uint s, uint l, uint2 v, constant gpuEnv &env) {\n"
  "  if (__builtin_expect(i < bd.fast_cnt && ulong(o) + 8ul <= ulong(bd.fast_olim) && s == 0u, 1)) {\n"
  "    ulong rel = ulong(i) * ulong(bd.stride) + ulong(o);\n"
  "    device uint *p = ((device uint *)(bd.host & ~3ul)) + ((uint(rel) + (uint(bd.host) & 3u)) >> 2);\n"
  "    p[0] = v.x; p[1] = v.y;\n"
  "    return;\n"
  "  }\n"
  "  if (__builtin_expect(bd.fast_cnt != 0u && i >= bd.fast_cnt, 1)) return;\n"
  "  v2_bstore2_slow(bd.d, i, o, s, l, v, env);\n"
  "}\n"
  "V2_BDLD_ATTR void v2_bd_store3(thread const V2BD &bd, uint i, uint o, uint s, uint l, uint3 v, constant gpuEnv &env) {\n"
  "  if (__builtin_expect(i < bd.fast_cnt && ulong(o) + 12ul <= ulong(bd.fast_olim) && s == 0u, 1)) {\n"
  "    ulong rel = ulong(i) * ulong(bd.stride) + ulong(o);\n"
  "    device uint *p = ((device uint *)(bd.host & ~3ul)) + ((uint(rel) + (uint(bd.host) & 3u)) >> 2);\n"
  "    p[0] = v.x; p[1] = v.y; p[2] = v.z;\n"
  "    return;\n"
  "  }\n"
  "  if (__builtin_expect(bd.fast_cnt != 0u && i >= bd.fast_cnt, 1)) return;\n"
  "  v2_bstore3_slow(bd.d, i, o, s, l, v, env);\n"
  "}\n"
  "V2_BDLD_ATTR void v2_bd_store4(thread const V2BD &bd, uint i, uint o, uint s, uint l, uint4 v, constant gpuEnv &env) {\n"
  "  if (__builtin_expect(i < bd.fast_cnt && ulong(o) + 16ul <= ulong(bd.fast_olim) && s == 0u, 1)) {\n"
  "    ulong rel = ulong(i) * ulong(bd.stride) + ulong(o);\n"
  "    device uint *p = ((device uint *)(bd.host & ~3ul)) + ((uint(rel) + (uint(bd.host) & 3u)) >> 2);\n"
  "    p[0] = v.x; p[1] = v.y; p[2] = v.z; p[3] = v.w;\n"
  "    return;\n"
  "  }\n"
  "  if (__builtin_expect(bd.fast_cnt != 0u && i >= bd.fast_cnt, 1)) return;\n"
  "  v2_bstore4_slow(bd.d, i, o, s, l, v, env);\n"
  "}\n"
  "V2_BDLD_ATTR void v2_bd_store1_0(thread const V2BD &bd, uint o, uint s, uint l, uint v, constant gpuEnv &env) {\n"
  "  if (__builtin_expect((bd.fast_cnt == 0u || s == 0u) && ulong(s) + ulong(o) + 4ul <= ulong(bd.fast_olim), 1)) {\n"
  "    ((device uint *)(bd.host & ~3ul))[(s + o + (uint(bd.host) & 3u)) >> 2] = v;\n"
  "    return;\n"
  "  }\n"
  "  v2_bstore1_slow(bd.d, 0u, o, s, l, v, env);\n"
  "}\n"
  "V2_BDLD_ATTR void v2_bd_store2_0(thread const V2BD &bd, uint o, uint s, uint l, uint2 v, constant gpuEnv &env) {\n"
  "  if (__builtin_expect((bd.fast_cnt == 0u || s == 0u) && ulong(s) + ulong(o) + 8ul <= ulong(bd.fast_olim), 1)) {\n"
  "    device uint *p = ((device uint *)(bd.host & ~3ul)) + ((s + o + (uint(bd.host) & 3u)) >> 2);\n"
  "    p[0] = v.x; p[1] = v.y;\n"
  "    return;\n"
  "  }\n"
  "  v2_bstore2_slow(bd.d, 0u, o, s, l, v, env);\n"
  "}\n"
  "V2_BDLD_ATTR void v2_bd_store3_0(thread const V2BD &bd, uint o, uint s, uint l, uint3 v, constant gpuEnv &env) {\n"
  "  if (__builtin_expect((bd.fast_cnt == 0u || s == 0u) && ulong(s) + ulong(o) + 12ul <= ulong(bd.fast_olim), 1)) {\n"
  "    device uint *p = ((device uint *)(bd.host & ~3ul)) + ((s + o + (uint(bd.host) & 3u)) >> 2);\n"
  "    p[0] = v.x; p[1] = v.y; p[2] = v.z;\n"
  "    return;\n"
  "  }\n"
  "  v2_bstore3_slow(bd.d, 0u, o, s, l, v, env);\n"
  "}\n"
  "V2_BDLD_ATTR void v2_bd_store4_0(thread const V2BD &bd, uint o, uint s, uint l, uint4 v, constant gpuEnv &env) {\n"
  "  if (__builtin_expect((bd.fast_cnt == 0u || s == 0u) && ulong(s) + ulong(o) + 16ul <= ulong(bd.fast_olim), 1)) {\n"
  "    device uint *p = ((device uint *)(bd.host & ~3ul)) + ((s + o + (uint(bd.host) & 3u)) >> 2);\n"
  "    p[0] = v.x; p[1] = v.y; p[2] = v.z; p[3] = v.w;\n"
  "    return;\n"
  "  }\n"
  "  v2_bstore4_slow(bd.d, 0u, o, s, l, v, env);\n"
  "}\n";

static const char v2BloadFastHelpers[] =
  "V2_BLOAD_ATTR uint v2_bload1_fast(uint4 d, uint idx, uint off, uint soff, uint lane, constant gpuEnv &env) {\n"
  "  if (__builtin_expect((d.y >> 31) != 0u, 0)) return v2_bload1_slow(d, idx, off, soff, lane, env);\n"
  "  uint stride = (d.y >> 16) & 0x3fffu, oob = (d.w >> 28) & 3u;\n"
  "  if ((d.w >> 23) & 1u) idx += lane;\n"
  "  bool in = idx < d.z;\n"
  "  uint n = d.z >= soff ? d.z - soff : 0u;\n"
  "  uint room = (oob == 0u) ? (in && off < stride ? ((stride - off + 3u) & ~3u) : 0u)\n"
  "            : (oob == 1u) ? (in ? ~0u : 0u)\n"
  "            : (oob == 2u) ? (d.z ? ~0u : 0u)\n"
  "            : (off < n ? n - off : 0u);\n"
  "  if (__builtin_expect(4u <= room, 1)) {\n"
  "    ulong va = (as_type<ulong>(uint2(d.x, d.y & 0xffffu)) + soff + ulong(idx) * stride + off) & ~3ul;\n"
  "#ifdef CODE\n"
  "    if (__builtin_expect(((va >> 40) & 0xfful) == 0xc5ul, 0)) return (uint(va) >> 2 < CODE ? code_[uint(va) >> 2] : 0u);\n"
  "#endif\n"
  "    return *(const device uint *)v2_xlate_va(va, env);\n"
  "  }\n"
  "  return 0u;\n"
  "}\n"
  "V2_BLOAD_ATTR uint2 v2_bload2_fast(uint4 d, uint idx, uint off, uint soff, uint lane, constant gpuEnv &env) {\n"
  "  if (__builtin_expect((d.y >> 31) != 0u, 0)) return v2_bload2_slow(d, idx, off, soff, lane, env);\n"
  "  uint stride = (d.y >> 16) & 0x3fffu, oob = (d.w >> 28) & 3u;\n"
  "  if ((d.w >> 23) & 1u) idx += lane;\n"
  "  bool in = idx < d.z;\n"
  "  uint n = d.z >= soff ? d.z - soff : 0u;\n"
  "  uint room = (oob == 0u) ? (in && off < stride ? ((stride - off + 3u) & ~3u) : 0u)\n"
  "            : (oob == 1u) ? (in ? ~0u : 0u)\n"
  "            : (oob == 2u) ? (d.z ? ~0u : 0u)\n"
  "            : (off < n ? n - off : 0u);\n"
  "  if (__builtin_expect(8u <= room, 1)) {\n"
  "    ulong va = (as_type<ulong>(uint2(d.x, d.y & 0xffffu)) + soff + ulong(idx) * stride + off) & ~3ul;\n"
  "#ifdef CODE\n"
  "    if (__builtin_expect(((va >> 40) & 0xfful) == 0xc5ul, 0)) return v2_bload2_slow(d, idx, off, soff, lane, env);\n"
  "#endif\n"
  "    const device uint *p = (const device uint *)v2_xlate_va(va, env);\n"
  "    return uint2(p[0], p[1]);\n"
  "  }\n"
  "  return (4u <= room) ? v2_bload2_slow(d, idx, off, soff, lane, env) : uint2(0u);\n"
  "}\n"
  "V2_BLOAD_ATTR uint3 v2_bload3_fast(uint4 d, uint idx, uint off, uint soff, uint lane, constant gpuEnv &env) {\n"
  "  if (__builtin_expect((d.y >> 31) != 0u, 0)) return v2_bload3_slow(d, idx, off, soff, lane, env);\n"
  "  uint stride = (d.y >> 16) & 0x3fffu, oob = (d.w >> 28) & 3u;\n"
  "  if ((d.w >> 23) & 1u) idx += lane;\n"
  "  bool in = idx < d.z;\n"
  "  uint n = d.z >= soff ? d.z - soff : 0u;\n"
  "  uint room = (oob == 0u) ? (in && off < stride ? ((stride - off + 3u) & ~3u) : 0u)\n"
  "            : (oob == 1u) ? (in ? ~0u : 0u)\n"
  "            : (oob == 2u) ? (d.z ? ~0u : 0u)\n"
  "            : (off < n ? n - off : 0u);\n"
  "  if (__builtin_expect(12u <= room, 1)) {\n"
  "    ulong va = (as_type<ulong>(uint2(d.x, d.y & 0xffffu)) + soff + ulong(idx) * stride + off) & ~3ul;\n"
  "#ifdef CODE\n"
  "    if (__builtin_expect(((va >> 40) & 0xfful) == 0xc5ul, 0)) return v2_bload3_slow(d, idx, off, soff, lane, env);\n"
  "#endif\n"
  "    const device uint *p = (const device uint *)v2_xlate_va(va, env);\n"
  "    return uint3(p[0], p[1], p[2]);\n"
  "  }\n"
  "  return (4u <= room) ? v2_bload3_slow(d, idx, off, soff, lane, env) : uint3(0u);\n"
  "}\n"
  "V2_BLOAD_ATTR uint4 v2_bload4_fast(uint4 d, uint idx, uint off, uint soff, uint lane, constant gpuEnv &env) {\n"
  "  if (__builtin_expect((d.y >> 31) != 0u, 0)) return v2_bload4_slow(d, idx, off, soff, lane, env);\n"
  "  uint stride = (d.y >> 16) & 0x3fffu, oob = (d.w >> 28) & 3u;\n"
  "  if ((d.w >> 23) & 1u) idx += lane;\n"
  "  bool in = idx < d.z;\n"
  "  uint n = d.z >= soff ? d.z - soff : 0u;\n"
  "  uint room = (oob == 0u) ? (in && off < stride ? ((stride - off + 3u) & ~3u) : 0u)\n"
  "            : (oob == 1u) ? (in ? ~0u : 0u)\n"
  "            : (oob == 2u) ? (d.z ? ~0u : 0u)\n"
  "            : (off < n ? n - off : 0u);\n"
  "  if (__builtin_expect(16u <= room, 1)) {\n"
  "    ulong va = (as_type<ulong>(uint2(d.x, d.y & 0xffffu)) + soff + ulong(idx) * stride + off) & ~3ul;\n"
  "#ifdef CODE\n"
  "    if (__builtin_expect(((va >> 40) & 0xfful) == 0xc5ul, 0)) return v2_bload4_slow(d, idx, off, soff, lane, env);\n"
  "#endif\n"
  "    const device uint *p = (const device uint *)v2_xlate_va(va, env);\n"
  "    return uint4(p[0], p[1], p[2], p[3]);\n"
  "  }\n"
  "  return (4u <= room) ? v2_bload4_slow(d, idx, off, soff, lane, env) : uint4(0u);\n"
  "}\n";

static const char v2WriteHelpers[] =
  "inline ulong g_host_w(ulong t, constant gpuEnv &w) {\n"
  "  t &= 0xfffffffffful;\n"
  "  uint band = uint(t >> 30);\n"
  "  if (__builtin_expect((band - 512u) >= 508u, 0)) {\n"
  "#ifdef XN_FAULT_TRAP\n"
  "    if (t != 0ul) {\n"
  "      device atomic_uint *fc = (device atomic_uint *)w.fault + 24;\n"
  "      if (atomic_fetch_add_explicit(fc, 1u, memory_order_relaxed) == 0u) {\n"
  "        device uint *f = (device uint *)w.fault + 24;\n"
  "        f[1] = w.tag; *(device ulong *)(f + 2) = t;\n"
  "      }\n"
  "    }\n"
  "#endif\n"
  "    return 0ul;\n"
  "  }\n"
  "  return t + ((constant ulong *)w.window)[band];\n"
  "}\n"
  "inline void g_storew(Buf b, uint k, uint v, constant gpuEnv &w) { if (4u * k + 4u <= b.room) { ulong p = g_host_w((b.at + k * b.step) & ~3ul, w); if (p) *(device uint *)p = v; } }\n"
  "inline void g_storew_coh(Buf b, uint k, uint v, constant gpuEnv &w) { if (4u * k + 4u <= b.room) { ulong p = g_host_w((b.at + k * b.step) & ~3ul, w); if (p) *(coherent(device) device uint *)p = v; } }\n"
  "inline void g_storew_x2(Buf b, uint2 v, constant gpuEnv &w) { if (b.step == 4u && 8u <= b.room && g_in_aperture(b.at + 4ul)) { ulong pa = g_host_w(b.at & ~3ul, w); if (pa) { device uint *p = (device uint *)pa; p[0] = v.x; p[1] = v.y; } } else { g_storew(b, 0u, v.x, w); g_storew(b, 1u, v.y, w); } }\n"
  "inline void g_storew_x3(Buf b, uint3 v, constant gpuEnv &w) { if (b.step == 4u && 12u <= b.room && g_in_aperture(b.at + 8ul)) { ulong pa = g_host_w(b.at & ~3ul, w); if (pa) { device uint *p = (device uint *)pa; p[0] = v.x; p[1] = v.y; p[2] = v.z; } } else { g_storew(b, 0u, v.x, w); g_storew(b, 1u, v.y, w); g_storew(b, 2u, v.z, w); } }\n"
  "inline void g_storew_x4(Buf b, uint4 v, constant gpuEnv &w) { if (b.step == 4u && 16u <= b.room && g_in_aperture(b.at + 12ul)) { ulong pa = g_host_w(b.at & ~3ul, w); if (pa) { device uint *p = (device uint *)pa; p[0] = v.x; p[1] = v.y; p[2] = v.z; p[3] = v.w; } } else { g_storew(b, 0u, v.x, w); g_storew(b, 1u, v.y, w); g_storew(b, 2u, v.z, w); g_storew(b, 3u, v.w, w); } }\n"
  "inline void g_storew_x2_coh(Buf b, uint2 v, constant gpuEnv &w) { if (b.step == 4u && 8u <= b.room && g_in_aperture(b.at + 4ul)) { ulong pa = g_host_w(b.at & ~3ul, w); if (pa) { coherent(device) device uint *p = (coherent(device) device uint *)pa; p[0] = v.x; p[1] = v.y; } } else { g_storew_coh(b, 0u, v.x, w); g_storew_coh(b, 1u, v.y, w); } }\n"
  "inline void g_storew_x3_coh(Buf b, uint3 v, constant gpuEnv &w) { if (b.step == 4u && 12u <= b.room && g_in_aperture(b.at + 8ul)) { ulong pa = g_host_w(b.at & ~3ul, w); if (pa) { coherent(device) device uint *p = (coherent(device) device uint *)pa; p[0] = v.x; p[1] = v.y; p[2] = v.z; } } else { g_storew_coh(b, 0u, v.x, w); g_storew_coh(b, 1u, v.y, w); g_storew_coh(b, 2u, v.z, w); } }\n"
  "inline void g_storew_x4_coh(Buf b, uint4 v, constant gpuEnv &w) { if (b.step == 4u && 16u <= b.room && g_in_aperture(b.at + 12ul)) { ulong pa = g_host_w(b.at & ~3ul, w); if (pa) { coherent(device) device uint *p = (coherent(device) device uint *)pa; p[0] = v.x; p[1] = v.y; p[2] = v.z; p[3] = v.w; } } else { g_storew_coh(b, 0u, v.x, w); g_storew_coh(b, 1u, v.y, w); g_storew_coh(b, 2u, v.z, w); g_storew_coh(b, 3u, v.w, w); } }\n"
  "inline void g_storew1(Buf b, uint v, constant gpuEnv &w) { if (1u <= b.room) { ulong p = g_host_w(b.at, w); if (p) *(device uchar *)p = uchar(v); } }\n"
  "inline void g_storew2(Buf b, uint v, constant gpuEnv &w) { if (2u <= b.room) { ulong p = g_host_w(b.at & ~1ul, w); if (p) *(device ushort *)p = ushort(v); } }\n"
  "inline void g_storew1_coh(Buf b, uint v, constant gpuEnv &w) { if (1u <= b.room) { ulong p = g_host_w(b.at, w); if (p) *(coherent(device) device uchar *)p = uchar(v); } }\n"
  "inline void g_storew2_coh(Buf b, uint v, constant gpuEnv &w) { if (2u <= b.room) { ulong p = g_host_w(b.at & ~1ul, w); if (p) *(coherent(device) device ushort *)p = ushort(v); } }\n"
  "inline void g_vstorew2(ulong t, uint2 v, constant gpuEnv &w) { if (g_in_aperture(t + 4ul)) { ulong pa = g_host_w(t & ~3ul, w); if (pa) { device uint *p = (device uint *)pa; p[0] = v.x; p[1] = v.y; } } else { ulong p0 = g_host_w(t & ~3ul, w); if (p0) *(device uint *)p0 = v.x; ulong p1 = g_host_w((t + 4ul) & ~3ul, w); if (p1) *(device uint *)p1 = v.y; } }\n"
  "inline void g_vstorew3(ulong t, uint3 v, constant gpuEnv &w) { if (g_in_aperture(t + 8ul)) { ulong pa = g_host_w(t & ~3ul, w); if (pa) { device uint *p = (device uint *)pa; p[0] = v.x; p[1] = v.y; p[2] = v.z; } } else { ulong p0 = g_host_w(t & ~3ul, w); if (p0) *(device uint *)p0 = v.x; ulong p1 = g_host_w((t + 4ul) & ~3ul, w); if (p1) *(device uint *)p1 = v.y; ulong p2 = g_host_w((t + 8ul) & ~3ul, w); if (p2) *(device uint *)p2 = v.z; } }\n"
  "inline void g_vstorew4(ulong t, uint4 v, constant gpuEnv &w) { if (g_in_aperture(t + 12ul)) { ulong pa = g_host_w(t & ~3ul, w); if (pa) { device uint *p = (device uint *)pa; p[0] = v.x; p[1] = v.y; p[2] = v.z; p[3] = v.w; } } else { ulong p0 = g_host_w(t & ~3ul, w); if (p0) *(device uint *)p0 = v.x; ulong p1 = g_host_w((t + 4ul) & ~3ul, w); if (p1) *(device uint *)p1 = v.y; ulong p2 = g_host_w((t + 8ul) & ~3ul, w); if (p2) *(device uint *)p2 = v.z; ulong p3 = g_host_w((t + 12ul) & ~3ul, w); if (p3) *(device uint *)p3 = v.w; } }\n"
  "inline void g_vstorew2_coh(ulong t, uint2 v, constant gpuEnv &w) { if (g_in_aperture(t + 4ul)) { ulong pa = g_host_w(t & ~3ul, w); if (pa) { coherent(device) device uint *p = (coherent(device) device uint *)pa; p[0] = v.x; p[1] = v.y; } } else { ulong p0 = g_host_w(t & ~3ul, w); if (p0) *(coherent(device) device uint *)p0 = v.x; ulong p1 = g_host_w((t + 4ul) & ~3ul, w); if (p1) *(coherent(device) device uint *)p1 = v.y; } }\n"
  "inline void g_vstorew3_coh(ulong t, uint3 v, constant gpuEnv &w) { if (g_in_aperture(t + 8ul)) { ulong pa = g_host_w(t & ~3ul, w); if (pa) { coherent(device) device uint *p = (coherent(device) device uint *)pa; p[0] = v.x; p[1] = v.y; p[2] = v.z; } } else { ulong p0 = g_host_w(t & ~3ul, w); if (p0) *(coherent(device) device uint *)p0 = v.x; ulong p1 = g_host_w((t + 4ul) & ~3ul, w); if (p1) *(coherent(device) device uint *)p1 = v.y; ulong p2 = g_host_w((t + 8ul) & ~3ul, w); if (p2) *(coherent(device) device uint *)p2 = v.z; } }\n"
  "inline void g_vstorew4_coh(ulong t, uint4 v, constant gpuEnv &w) { if (g_in_aperture(t + 12ul)) { ulong pa = g_host_w(t & ~3ul, w); if (pa) { coherent(device) device uint *p = (coherent(device) device uint *)pa; p[0] = v.x; p[1] = v.y; p[2] = v.z; p[3] = v.w; } } else { ulong p0 = g_host_w(t & ~3ul, w); if (p0) *(coherent(device) device uint *)p0 = v.x; ulong p1 = g_host_w((t + 4ul) & ~3ul, w); if (p1) *(coherent(device) device uint *)p1 = v.y; ulong p2 = g_host_w((t + 8ul) & ~3ul, w); if (p2) *(coherent(device) device uint *)p2 = v.z; ulong p3 = g_host_w((t + 12ul) & ~3ul, w); if (p3) *(coherent(device) device uint *)p3 = v.w; } }\n";

static const char v2ImgCoreHelpers[] =
  "__attribute__((always_inline)) static inline uint v2_vcls(uint word1) {\n"
  "  uint f = (word1 >> 20) & 0x1ffu;\n"
  "  uint b0 = uint(0x5041010008140820ul >> min(f - 1u, 63u)) & 3u;\n"
  "  uint b1 = (0x92u >> min(f - 69u, 7u)) & 3u;\n"
  "  uint b = select(select(0u, b1, f - 69u < 8u), b0, f - 1u < 63u);\n"
  "  return (b >> 1) | ((b & 1u) << 1);\n"
  "}\n"
  "__attribute__((always_inline)) static inline uint v2_view_fast_u(uint4 a, uint4 b, constant gpuEnv &env, bool tell) {\n"
  "#if defined(XN_GPU_TRIPWIRES) || defined(XN_FAULT_TRAP)\n"
  "  return g_view_u(a, b, env, tell);\n"
  "#else\n"
  "  (void)tell;\n"
  "  uint row = b.x & 0xffffffu;\n"
  "  bool ours = ((a.x ^ 0x54230001u) | (b.z ^ ~b.x)) == 0u;\n"
  "  if (__builtin_expect(ours && row != 0u && row < env.nviews && VIEWS_U[row].generation == b.y, 1)) return row;\n"
  "  return 0u;\n"
  "#endif\n"
  "}\n"
  "__attribute__((always_inline)) static inline uint v2_view_fast_d(uint4 a, uint4 b, constant gpuEnv &env, bool tell) {\n"
  "#if defined(XN_GPU_TRIPWIRES) || defined(XN_FAULT_TRAP)\n"
  "  return g_view(a, b, env, tell);\n"
  "#else\n"
  "  (void)tell;\n"
  "  uint row = b.x & 0xffffffu;\n"
  "  bool ours = ((a.x ^ 0x54230001u) | (b.z ^ ~b.x)) == 0u;\n"
  "  if (__builtin_expect(ours && row != 0u && row < env.nviews && VIEWS[row].generation == b.y, 1)) return row;\n"
  "  return 0u;\n"
  "#endif\n"
  "}\n"
  "__attribute__((always_inline)) static inline uint v2_samp_fast(uint4 a, constant gpuEnv &env, bool tell, bool is_cmp) {\n"
  "#if defined(XN_GPU_TRIPWIRES) || defined(XN_FAULT_TRAP)\n"
  "  return g_sampler_u(a, env, tell, is_cmp);\n"
  "#else\n"
  "  bool ours = ((a.y ^ ~a.x) | ((a.x >> 24) ^ 0x5eu) | a.z) == 0u;\n"
  "  if (__builtin_expect(ours, 1)) { uint row = a.x & 0xffffffu; return __builtin_expect(row != 0u && row < env.nsamplers, 1) ? row : 0u; }\n"
  "  return g_sampler_slow(a, env, tell, is_cmp);\n"
  "#endif\n"
  "}\n"
  "__attribute__((always_inline)) static inline uint v2_layer(float z) { return uint(rint(clamp(z, 0.0f, 65535.0f))); }\n";

static const char v2ImgReadHelpers[] =
  "template <typename T> __attribute__((always_inline)) static inline uint4 v2_read1(T t, uint x) { return as_type<uint4>(t.read(x)); }\n"
  "template <typename T> __attribute__((always_inline)) static inline uint4 v2_read1a(T t, uint x, uint s) { return __builtin_expect(s < t.get_array_size(), 1) ? as_type<uint4>(t.read(x, s)) : uint4(0u); }\n"
  "template <typename T> __attribute__((always_inline)) static inline uint4 v2_read2(T t, uint2 p, uint l) { return __builtin_expect(l < t.get_num_mip_levels(), 1) ? as_type<uint4>(t.read(p, l)) : uint4(0u); }\n"
  "template <typename T> __attribute__((always_inline)) static inline uint4 v2_read2_0(T t, uint2 p) { return as_type<uint4>(t.read(p, 0u)); }\n"
  "template <typename T> __attribute__((always_inline)) static inline uint4 v2_read2a(T t, uint2 p, uint s, uint l) { return __builtin_expect(l < t.get_num_mip_levels() && s < t.get_array_size(), 1) ? as_type<uint4>(t.read(p, s, l)) : uint4(0u); }\n"
  "template <typename T> __attribute__((always_inline)) static inline uint4 v2_read2a_0(T t, uint2 p, uint s) { return __builtin_expect(s < t.get_array_size(), 1) ? as_type<uint4>(t.read(p, s, 0u)) : uint4(0u); }\n"
  "template <typename T> __attribute__((always_inline)) static inline uint4 v2_read3(T t, uint3 p, uint l) { return __builtin_expect(l < t.get_num_mip_levels(), 1) ? as_type<uint4>(t.read(p, l)) : uint4(0u); }\n"
  "template <typename T> __attribute__((always_inline)) static inline uint4 v2_read3_0(T t, uint3 p) { return as_type<uint4>(t.read(p, 0u)); }\n"
  "template <typename T> __attribute__((always_inline)) static inline uint4 v2_readc(T t, uint2 p, uint f, uint l) { uint sl = f / 6u; return __builtin_expect(l < t.get_num_mip_levels() && sl < t.get_array_size(), 1) ? as_type<uint4>(t.read(p, f % 6u, sl, l)) : uint4(0u); }\n"
  "template <typename T> __attribute__((always_inline)) static inline uint4 v2_readc_0(T t, uint2 p, uint f) { uint sl = f / 6u; return __builtin_expect(sl < t.get_array_size(), 1) ? as_type<uint4>(t.read(p, f % 6u, sl, 0u)) : uint4(0u); }\n";

static const char v2ImgGatherHelpers[] =
  "// Texture gather helpers: inline on normal shaders (0 OOL calls!), outlined cold uint/int on megashaders\n"
  "#ifdef V2_MEGA\n"
  "#define V2_GI_ATTR __attribute__((noinline)) static\n"
  "#else\n"
  "#define V2_GI_ATTR V2_IMG_ATTR\n"
  "#endif\n"
  "#define V2_G2I(S, C) V2_GI_ATTR uint4 v2_gath2_##S##_i(uint r, uint k, sampler s, float2 uv, int2 o, constant gpuEnv &env) { return k == 1u ? (*(device const texture2d<uint> *)&VIEWS[r].read).gather(s, uv, o, C) : as_type<uint4>((*(device const texture2d<int> *)&VIEWS[r].read).gather(s, uv, o, C)); } V2_GI_ATTR uint4 v2_gath2_##S##_i_u(uint r, uint k, sampler s, float2 uv, int2 o, constant gpuEnv &env) { return k == 1u ? (*(constant texture2d<uint> *)&VIEWS_U[r].read).gather(s, uv, o, C) : as_type<uint4>((*(constant texture2d<int> *)&VIEWS_U[r].read).gather(s, uv, o, C)); }\n"
  "#define V2_G2AI(S, C) V2_GI_ATTR uint4 v2_gath2a_##S##_i(uint r, uint k, sampler s, float2 uv, uint sl, int2 o, constant gpuEnv &env) { return k == 1u ? (*(device const texture2d_array<uint> *)&VIEWS[r].read).gather(s, uv, sl, o, C) : as_type<uint4>((*(device const texture2d_array<int> *)&VIEWS[r].read).gather(s, uv, sl, o, C)); } V2_GI_ATTR uint4 v2_gath2a_##S##_i_u(uint r, uint k, sampler s, float2 uv, uint sl, int2 o, constant gpuEnv &env) { return k == 1u ? (*(constant texture2d_array<uint> *)&VIEWS_U[r].read).gather(s, uv, sl, o, C) : as_type<uint4>((*(constant texture2d_array<int> *)&VIEWS_U[r].read).gather(s, uv, sl, o, C)); }\n"
  "V2_G2I(x, component::x) V2_G2I(y, component::y) V2_G2I(z, component::z) V2_G2I(w, component::w)\n"
  "V2_G2AI(x, component::x) V2_G2AI(y, component::y) V2_G2AI(z, component::z) V2_G2AI(w, component::w)\n"
  "#undef V2_GI_ATTR\n"
  "#undef V2_G2I\n"
  "#undef V2_G2AI\n";

static const char v2ImgStoreHelpers[] =
  // R86-24b (L5): also the ticket's RB-1b slot row (images.metal g_mark_slot: env.tag bits 31..25 = slot + 1, view
  // row 0's word3 / levels = the slot buffer address, slot k at k * 32768 B).
  "__attribute__((always_inline)) static inline void v2_mark_uav(uint row, constant gpuEnv &env, bool unif) {\n"
  "  if (!unif || simd_is_first()) {\n"
  "    ulong p = VIEWS_U[0].write;\n"
  "    if (__builtin_expect(p != 0ul && row != 0u && row < 262144u, 1)) {\n"
  "      device atomic_uint *m = (device atomic_uint *)p;\n"
  "      uint bit = 1u << (row & 31u);\n"
  "      if (__builtin_expect((atomic_load_explicit(&m[row >> 5], memory_order_relaxed) & bit) == 0u, 0))\n"
  "        atomic_fetch_or_explicit(&m[row >> 5], bit, memory_order_relaxed);\n"
  "    }\n"
  "    uint s1 = env.tag >> 25u;\n"
  "    if (__builtin_expect(s1 != 0u && s1 <= 64u && row != 0u && row < 262144u, 0)) {\n"
  "      ulong sp = ulong(VIEWS_U[0].word3) | (ulong(VIEWS_U[0].levels) << 32);\n"
  "      if (sp != 0ul) {\n"
  "        device atomic_uint *q = (device atomic_uint *)(sp + ulong(s1 - 1u) * 32768ul);\n"
  "        uint qb = 1u << (row & 31u);\n"
  "        if ((atomic_load_explicit(&q[row >> 5], memory_order_relaxed) & qb) == 0u)\n"
  "          atomic_fetch_or_explicit(&q[row >> 5], qb, memory_order_relaxed);\n"
  "      }\n"
  "    }\n"
  "  }\n"
  "}\n"
  "#ifdef V2_MEGA\n"
  "#define V2_ST_COLD(N, M, T, A) __attribute__((noinline)) static void N##_i(uint r, uint k, uint4 d, A p, constant gpuEnv &env) { if (k == 1u) (*(M T<uint, access::write> *)&VIEWS[r].write).write(d, p); else (*(M T<int, access::write> *)&VIEWS[r].write).write(as_type<int4>(d), p); } inline void N(uint r, uint k, uint4 d, A p, constant gpuEnv &env) { if (__builtin_expect(k == 0u, 1)) (*(M T<float, access::write> *)&VIEWS[r].write).write(as_type<float4>(d), p); else N##_i(r, k, d, p, env); }\n"
  "#define V2_STA_COLD(N, M, T, A) __attribute__((noinline)) static void N##_i(uint r, uint k, uint4 d, A p, uint s, constant gpuEnv &env) { if (k == 1u) { T<uint, access::write> t = *(M T<uint, access::write> *)&VIEWS[r].write; if (s < t.get_array_size()) t.write(d, p, s); } else { T<int, access::write> t = *(M T<int, access::write> *)&VIEWS[r].write; if (s < t.get_array_size()) t.write(as_type<int4>(d), p, s); } } inline void N(uint r, uint k, uint4 d, A p, uint s, constant gpuEnv &env) { if (__builtin_expect(k == 0u, 1)) { T<float, access::write> t = *(M T<float, access::write> *)&VIEWS[r].write; if (__builtin_expect(s < t.get_array_size(), 1)) t.write(as_type<float4>(d), p, s); } else N##_i(r, k, d, p, s, env); }\n"
  "#define V2_ST_COLD_U(N, T, A) __attribute__((noinline)) static void N##_i(uint r, uint k, uint4 d, A p, constant gpuEnv &env) { if (k == 1u) (*(constant T<uint, access::write> *)&VIEWS_U[r].write).write(d, p); else (*(constant T<int, access::write> *)&VIEWS_U[r].write).write(as_type<int4>(d), p); } inline void N(uint r, uint k, uint4 d, A p, constant gpuEnv &env) { if (__builtin_expect(k == 0u, 1)) (*(constant T<float, access::write> *)&VIEWS_U[r].write).write(as_type<float4>(d), p); else N##_i(r, k, d, p, env); }\n"
  "#define V2_STA_COLD_U(N, T, A) __attribute__((noinline)) static void N##_i(uint r, uint k, uint4 d, A p, uint s, constant gpuEnv &env) { if (k == 1u) { T<uint, access::write> t = *(constant T<uint, access::write> *)&VIEWS_U[r].write; if (s < t.get_array_size()) t.write(d, p, s); } else { T<int, access::write> t = *(constant T<int, access::write> *)&VIEWS_U[r].write; if (s < t.get_array_size()) t.write(as_type<int4>(d), p, s); } } inline void N(uint r, uint k, uint4 d, A p, uint s, constant gpuEnv &env) { if (__builtin_expect(k == 0u, 1)) { T<float, access::write> t = *(constant T<float, access::write> *)&VIEWS_U[r].write; if (__builtin_expect(s < t.get_array_size(), 1)) t.write(as_type<float4>(d), p, s); } else N##_i(r, k, d, p, s, env); }\n"
  "#else\n"
  "#define V2_ST_COLD(N, M, T, A) V2_IMG_ATTR void N(uint r, uint k, uint4 d, A p, constant gpuEnv &env) { if (__builtin_expect(k == 0u, 1)) (*(M T<float, access::write> *)&VIEWS[r].write).write(as_type<float4>(d), p); else if (k == 1u) (*(M T<uint, access::write> *)&VIEWS[r].write).write(d, p); else (*(M T<int, access::write> *)&VIEWS[r].write).write(as_type<int4>(d), p); }\n"
  "#define V2_STA_COLD(N, M, T, A) V2_IMG_ATTR void N(uint r, uint k, uint4 d, A p, uint s, constant gpuEnv &env) { if (__builtin_expect(k == 0u, 1)) { T<float, access::write> t = *(M T<float, access::write> *)&VIEWS[r].write; if (__builtin_expect(s < t.get_array_size(), 1)) t.write(as_type<float4>(d), p, s); } else if (k == 1u) { T<uint, access::write> t = *(M T<uint, access::write> *)&VIEWS[r].write; if (s < t.get_array_size()) t.write(d, p, s); } else { T<int, access::write> t = *(M T<int, access::write> *)&VIEWS[r].write; if (s < t.get_array_size()) t.write(as_type<int4>(d), p, s); } }\n"
  "#define V2_ST_COLD_U(N, T, A) V2_IMG_ATTR void N(uint r, uint k, uint4 d, A p, constant gpuEnv &env) { if (__builtin_expect(k == 0u, 1)) (*(constant T<float, access::write> *)&VIEWS_U[r].write).write(as_type<float4>(d), p); else if (k == 1u) (*(constant T<uint, access::write> *)&VIEWS_U[r].write).write(d, p); else (*(constant T<int, access::write> *)&VIEWS_U[r].write).write(as_type<int4>(d), p); }\n"
  "#define V2_STA_COLD_U(N, T, A) V2_IMG_ATTR void N(uint r, uint k, uint4 d, A p, uint s, constant gpuEnv &env) { if (__builtin_expect(k == 0u, 1)) { T<float, access::write> t = *(constant T<float, access::write> *)&VIEWS_U[r].write; if (__builtin_expect(s < t.get_array_size(), 1)) t.write(as_type<float4>(d), p, s); } else if (k == 1u) { T<uint, access::write> t = *(constant T<uint, access::write> *)&VIEWS_U[r].write; if (s < t.get_array_size()) t.write(d, p, s); } else { T<int, access::write> t = *(constant T<int, access::write> *)&VIEWS_U[r].write; if (s < t.get_array_size()) t.write(as_type<int4>(d), p, s); } }\n"
  "#endif\n"
  "V2_ST_COLD(v2_st1, device const, texture1d, uint) V2_ST_COLD(v2_st2, device const, texture2d, uint2) V2_ST_COLD(v2_st3, device const, texture3d, uint3)\n"
  "V2_STA_COLD(v2_st2a, device const, texture2d_array, uint2)\n"
  "V2_ST_COLD_U(v2_st1_u, texture1d, uint) V2_ST_COLD_U(v2_st2_u, texture2d, uint2) V2_ST_COLD_U(v2_st3_u, texture3d, uint3)\n"
  "V2_STA_COLD_U(v2_st2a_u, texture2d_array, uint2)\n"
  "#undef V2_ST_COLD\n"
  "#undef V2_STA_COLD\n"
  "#undef V2_ST_COLD_U\n"
  "#undef V2_STA_COLD_U\n";

static const char v2FmtHelpers[] =
  "V2_FMT_ATTR uint4 v2_fetchD_fast(uint4 d, uint idx, uint off, uint soff, uint lane, uint want, constant gpuEnv &env) {\n"
  "  uint fmt = (d.w >> 12) & 0x7fu, sel = d.w & 0xfffu;\n"
  "  uint raw_dw = (fmt >= 20u && fmt <= 22u) ? 1u : (fmt >= 62u && fmt <= 64u) ? 2u\n"
  "              : (fmt >= 72u && fmt <= 74u) ? 3u : (fmt >= 75u && fmt <= 77u) ? 4u : 0u;\n"
  "  uint smask = (want == 1u) ? 0x7u : (want == 2u) ? 0x3fu : (want == 3u) ? 0x1ffu : 0xfffu;\n"
  "  bool id_sel = ((sel & smask) == (0xfacu & smask));\n"
  "  bool lin = ((d.y & 0x80000000u) == 0u) & ((d.w & 0x00800000u) == 0u);\n"
  "  if (__builtin_expect(lin & id_sel & (want <= raw_dw), 1)) {\n"
  "    uint stride = (d.y >> 16) & 0x3fffu;\n"
  "    uint oob = (d.w >> 28) & 3u;\n"
  "    uint room = g_lin_room(d.z, stride, oob, idx, off, soff);\n"
  "    if (__builtin_expect((oob == 0u && room != 0u) || (4u * raw_dw <= room), 1)) {\n"
  "      ulong va = (as_type<ulong>(uint2(d.x, d.y & 0xffffu)) + ulong(soff) + ulong(idx) * ulong(stride) + ulong(off)) & ~3ul;\n"
  "      if (__builtin_expect((uint(va) & 0x3fffffffu) <= (0x40000000u - 4u * want), 1)) {\n"
  "        const device uint *p = (const device uint *)v2_xlate_va(va, env);\n"
  "        return uint4(p[0], want > 1u ? p[1] : 0u, want > 2u ? p[2] : 0u, want > 3u ? p[3] : 0u);\n"
  "      }\n"
  "    } else return uint4(0u);\n"
  "  }\n"
  "  return g_fetchD_bd_slow(d, idx, off, soff, lane, want, env);\n"
  "}\n";

// Only in a text made with facts (e2RowLoad, e2PlainLoad): no way for other formats, because the draw then runs the version without facts.
static const char v2RowHelpers[] =
  "template <uint N> __attribute__((always_inline)) static inline uint4 v2_row_load(const device NativeSlot &sl, uint i, uint o) {\n"
  "  uint4 r = uint4(0u);\n"
  "  if (i < sl.generation) {\n"
  "    const device uint *p = (const device uint *)(sl.address_or_read_id + ulong(i) * ulong(sl.stride_format) + ulong(o));\n"
  "    for (uint k = 0u; k < N; k++) r[k] = p[k];\n"
  "  }\n"
  "  return r;\n"
  "}\n"
  "#define V2_CB_IN(N, T, V, S, A) __attribute__((always_inline)) static inline T v2_nb_cbi##N##S(const device NativeSlot &sl, uint o) { A uint *q = (A uint *)sl.address_or_read_id + (o >> 2); return V; }\n"
  "V2_CB_IN(1, uint, q[0], _c, constant) V2_CB_IN(2, uint2, uint2(q[0], q[1]), _c, constant) V2_CB_IN(4, uint4, uint4(q[0], q[1], q[2], q[3]), _c, constant)\n"
  "V2_CB_IN(1, uint, q[0], _d, const device) V2_CB_IN(2, uint2, uint2(q[0], q[1]), _d, const device) V2_CB_IN(4, uint4, uint4(q[0], q[1], q[2], q[3]), _d, const device)\n";
static const char v2PlainHelpers[] =
  "template <uint N> __attribute__((always_inline)) static inline uint4 v2_plain_fetch(uint4 d, uint idx, uint off, constant gpuEnv &env) {\n"
  "  uint stride = (d.y >> 16) & 0x3fffu;\n"
  "  uint4 r = uint4(0u);\n"
  "  if (idx < d.z) {\n"
  "    const device uint *p = (const device uint *)v2_xlate_va(as_type<ulong>(uint2(d.x, d.y & 0xffffu)) + ulong(idx) * ulong(stride) + ulong(off), env);\n"
  "    for (uint k = 0u; k < N; k++) r[k] = p[k];\n"
  "  }\n"
  "  return r;\n"
  "}\n"
  "template <uint N> __attribute__((always_inline)) static inline uint4 v2_half_fetch(uint4 d, uint idx, uint off, constant gpuEnv &env) {\n"
  "  uint4 r = v2_plain_fetch<(N + 1u) / 2u>(d, idx, off, env), v = as_type<uint4>(float4(as_type<half4>(r.xy)));\n"
  "  if (idx >= d.z) return uint4(0u);\n"
  "  for (uint k = N; k < 4u; k++) v[k] = 0u;\n"
  "  return v;\n"
  "}\n";

static const char v2LeafInlineDefs[] =
  "__attribute__((always_inline)) static inline uint v2_bfeu(uint a, uint o, uint w) { return extract_bits(a, o, min(w, 32u - o)); }\n"
  "__attribute__((always_inline)) static inline int v2_bfei(int a, uint o, uint w) { return extract_bits(a, o, min(w, 32u - o)); }\n"
  "__attribute__((always_inline)) static inline bool v2_class(uint x, uint m) {\n"
  "  uint e = (x >> 23) & 255u, f = x & 0x7fffffu, s = x >> 31;\n"
  "  uint k = e == 255u ? (f ? (f >> 22 ? 1u : 0u) : s ? 2u : 9u) : e ? (s ? 3u : 8u) : f ? (s ? 4u : 7u) : s ? 5u : 6u;\n"
  "  return (bool)((m >> k) & 1u);\n"
  "}\n"
  "#define g_bfeu v2_bfeu\n"
  "#define g_bfei v2_bfei\n"
  "#define g_vbfeu v2_bfeu\n"
  "#define g_vbfei v2_bfei\n"
  "#define g_class v2_class\n";

static const char v2BvhHelpers[] =
  "inline bool g_bvh_slab(float3 lo, float3 hi, float3 orig, float3 id, float tmax_in, thread float &tmin_out) {\n"
  "  float3 t0 = (lo - orig) * id, t1 = (hi - orig) * id;\n"
  "  float3 l = precise::min(t0, t1), h = precise::max(t0, t1);\n"
  "  float tmin = precise::max(max3(l.x, l.y, l.z), 0.0f);\n"
  "  float tmax = precise::min(min3(h.x, h.y, h.z), tmax_in);\n"
  "  tmin_out = tmin;\n"
  "  return tmin <= tmax;\n"
  "}\n"
  "inline uint4 g_bvh_finish(uint4 ch, float4 td, uint mask, bool sort) {\n"
  "  if (mask == 0u) return uint4(0xffffffffu);\n"
  "  if (!sort) return ch;\n"
  "  if ((mask & (mask - 1u)) == 0u) {\n"
  "    uint h0 = (mask & 1u) ? ch.x : (mask & 2u) ? ch.y : (mask & 4u) ? ch.z : ch.w;\n"
  "    return uint4(h0, 0xffffffffu, 0xffffffffu, 0xffffffffu);\n"
  "  }\n"
  "  #define BVH_SW(A, B) { bool s_ = td.A > td.B; float ft_ = select(td.A, td.B, s_); td.B = select(td.B, td.A, s_); td.A = ft_; uint ct_ = select(ch.A, ch.B, s_); ch.B = select(ch.B, ch.A, s_); ch.A = ct_; }\n"
  "  BVH_SW(x, y); BVH_SW(z, w);\n"
  "  BVH_SW(x, z); BVH_SW(y, w);\n"
  "  BVH_SW(y, z);\n"
  "  #undef BVH_SW\n"
  "  return ch;\n"
  "}\n"
  "BVH_ATTR uint4 g_bvh_box16(device const uint4 *p4, float tmax_in, float3 orig, float3 inv_dir, bool sort) {\n"
  "  uint4 ch = p4[0];\n"
  "  if (all(ch == uint4(0xffffffffu))) return ch;\n"
  "  uint4 q1 = p4[1], q2 = p4[2], q3 = p4[3];\n"
  "  half4 h0 = as_type<half4>(q1.xy), h1 = as_type<half4>(q1.zw), h2 = as_type<half4>(q2.xy);\n"
  "  half4 h3 = as_type<half4>(q2.zw), h4 = as_type<half4>(q3.xy), h5 = as_type<half4>(q3.zw);\n"
  "  half3 lo0 = h0.xyz, hi0 = half3(h0.w, h1.xy);\n"
  "  half3 lo1 = half3(h1.zw, h2.x), hi1 = h2.yzw;\n"
  "  half3 lo2 = h3.xyz, hi2 = half3(h3.w, h4.xy);\n"
  "  half3 lo3 = half3(h4.zw, h5.x), hi3 = h5.yzw;\n"
  "  float t0_ = INFINITY, t1_ = INFINITY, t2_ = INFINITY, t3_ = INFINITY;\n"
  "  bool m0 = (ch.x != 0xffffffffu) && all(lo0 <= hi0) && g_bvh_slab(float3(lo0), float3(hi0), orig, inv_dir, tmax_in, t0_);\n"
  "  bool m1 = (ch.y != 0xffffffffu) && all(lo1 <= hi1) && g_bvh_slab(float3(lo1), float3(hi1), orig, inv_dir, tmax_in, t1_);\n"
  "  bool m2 = (ch.z != 0xffffffffu) && all(lo2 <= hi2) && g_bvh_slab(float3(lo2), float3(hi2), orig, inv_dir, tmax_in, t2_);\n"
  "  bool m3 = (ch.w != 0xffffffffu) && all(lo3 <= hi3) && g_bvh_slab(float3(lo3), float3(hi3), orig, inv_dir, tmax_in, t3_);\n"
  "  uint4 out = select(uint4(0xffffffffu), ch, bool4(m0, m1, m2, m3));\n"
  "  float4 td = select(float4(INFINITY), float4(t0_, t1_, t2_, t3_), bool4(m0, m1, m2, m3));\n"
  "  uint mask = (m0 ? 1u : 0u) | (m1 ? 2u : 0u) | (m2 ? 4u : 0u) | (m3 ? 8u : 0u);\n"
  "  return g_bvh_finish(out, td, mask, sort);\n"
  "}\n"
  "BVH_ATTR uint4 g_bvh_box32(device const uint4 *p4, float tmax_in, float3 orig, float3 inv_dir, bool sort) {\n"
  "  uint4 ch = p4[0];\n"
  "  if (all(ch == uint4(0xffffffffu))) return ch;\n"
  "  uint4 out = uint4(0xffffffffu); float4 td = float4(INFINITY); uint mask = 0u;\n"
  "  if ((ch.x & ch.y) != 0xffffffffu) {\n"
  "    uint4 q1 = p4[1], q2 = p4[2], q3 = p4[3];\n"
  "    float3 lo0 = as_type<float3>(q1.xyz), hi0 = as_type<float3>(uint3(q1.w, q2.xy));\n"
  "    float3 lo1 = as_type<float3>(uint3(q2.zw, q3.x)), hi1 = as_type<float3>(q3.yzw);\n"
  "    float t0_ = INFINITY, t1_ = INFINITY;\n"
  "    bool m0 = (ch.x != 0xffffffffu) && all(lo0 <= hi0) && g_bvh_slab(lo0, hi0, orig, inv_dir, tmax_in, t0_);\n"
  "    bool m1 = (ch.y != 0xffffffffu) && all(lo1 <= hi1) && g_bvh_slab(lo1, hi1, orig, inv_dir, tmax_in, t1_);\n"
  "    out.x = select(0xffffffffu, ch.x, m0); td.x = select(INFINITY, t0_, m0);\n"
  "    out.y = select(0xffffffffu, ch.y, m1); td.y = select(INFINITY, t1_, m1);\n"
  "    mask |= (m0 ? 1u : 0u) | (m1 ? 2u : 0u);\n"
  "  }\n"
  "  if ((ch.z & ch.w) != 0xffffffffu) {\n"
  "    uint4 q4 = p4[4], q5 = p4[5], q6 = p4[6];\n"
  "    float3 lo2 = as_type<float3>(q4.xyz), hi2 = as_type<float3>(uint3(q4.w, q5.xy));\n"
  "    float3 lo3 = as_type<float3>(uint3(q5.zw, q6.x)), hi3 = as_type<float3>(q6.yzw);\n"
  "    float t2_ = INFINITY, t3_ = INFINITY;\n"
  "    bool m2 = (ch.z != 0xffffffffu) && all(lo2 <= hi2) && g_bvh_slab(lo2, hi2, orig, inv_dir, tmax_in, t2_);\n"
  "    bool m3 = (ch.w != 0xffffffffu) && all(lo3 <= hi3) && g_bvh_slab(lo3, hi3, orig, inv_dir, tmax_in, t3_);\n"
  "    out.z = select(0xffffffffu, ch.z, m2); td.z = select(INFINITY, t2_, m2);\n"
  "    out.w = select(0xffffffffu, ch.w, m3); td.w = select(INFINITY, t3_, m3);\n"
  "    mask |= (m2 ? 4u : 0u) | (m3 ? 8u : 0u);\n"
  "  }\n"
  "  return g_bvh_finish(out, td, mask, sort);\n"
  "}\n"
  "BVH_ATTR uint4 g_bvh_tri(device const uint4 *p4, uint ntype, float tmax_in, float3 orig, float3 dir) {\n"
  "  uint4 q0 = p4[0], q1 = p4[1], q2 = p4[2], q3 = p4[3];\n"
  "  float3 a0 = as_type<float3>(q0.xyz), a1 = as_type<float3>(uint3(q0.w, q1.xy));\n"
  "  float3 a2 = as_type<float3>(uint3(q1.zw, q2.x)), a3 = as_type<float3>(q2.yzw), a4 = as_type<float3>(q3.xyz);\n"
  "  float3 v0 = (ntype == 0u) ? a0 : (ntype == 1u) ? a1 : a2;\n"
  "  float3 v1 = (ntype == 0u) ? a1 : (ntype <= 2u) ? a3 : a4;\n"
  "  float3 v2 = (ntype <= 1u) ? a2 : (ntype == 2u) ? a4 : a0;\n"
  "  float3 e1 = v1 - v0, e2 = v2 - v0, s = orig - v0;\n"
  "  float3 p3 = cross(dir, e2);\n"
  "  float det = dot(e1, p3), u = dot(s, p3);\n"
  "  uint sb = as_type<uint>(det) & 0x80000000u;\n"
  "  float ad = as_type<float>(as_type<uint>(det) ^ sb), su = as_type<float>(as_type<uint>(u) ^ sb);\n"
  "  if (ad > 0.0f && su >= 0.0f && su <= ad) {\n"
  "    float3 q = cross(s, e1);\n"
  "    float v = dot(dir, q), t = dot(e2, q);\n"
  "    float sv = as_type<float>(as_type<uint>(v) ^ sb), st = as_type<float>(as_type<uint>(t) ^ sb);\n"
  "    if (sv >= 0.0f && (su + sv) <= ad && st >= 0.0f && st <= tmax_in * ad) {\n"
  "      uint id = q3.w >> (8u * ntype), b0 = id & 3u, b1 = (id >> 2u) & 3u;\n"
  "      float w0 = det - u - v;\n"
  "      float r0 = b0 == 0u ? w0 : b0 == 1u ? u : b0 == 2u ? v : 0.0f;\n"
  "      float r1 = b1 == 0u ? w0 : b1 == 1u ? u : b1 == 2u ? v : 0.0f;\n"
  "      return as_type<uint4>(float4(t, det, r0, r1));\n"
  "    }\n"
  "  }\n"
  "  return as_type<uint4>(float4(INFINITY, 1.0f, 0.0f, 0.0f));\n"
  "}\n"
  "inline uint4 g_bvh_intersect(ulong node_ptr, ulong base, bool sort, float tmax_in, float3 orig, float3 dir, float3 inv_dir, constant ulong *win) {\n"
  "  uint ntype = uint(node_ptr & 7ul);\n"
  "  if (ntype >= 6u) return uint4(0xffffffffu);\n"
  "  ulong addr = (base + ((node_ptr & ~7ul) << 3)) & 0xfffffffffful;\n"
  "  uint band = uint(addr >> 30);\n"
  "  if (band < 4u) return ntype < 4u ? as_type<uint4>(float4(INFINITY, 1.0f, 0.0f, 0.0f)) : uint4(0xffffffffu);\n"
  "  device const uint4 *p4 = (device const uint4 *)(addr + win[band]);\n"
  "  if (ntype == 4u) return g_bvh_box16(p4, tmax_in, orig, inv_dir, sort);\n"
  "  if (ntype == 5u) return g_bvh_box32(p4, tmax_in, orig, inv_dir, sort);\n"
  "  return g_bvh_tri(p4, ntype, tmax_in, orig, dir);\n"
  "}\n";

typedef struct {
  V2Func *fn;
  const C *c;
  Text   *out;
  uint8_t *hoist_val;   // 1 if SSA value v must be declared at function scope (cross-block or PHI)
  uint32_t *val_slot;   // Out-of-SSA colored slot tag ((cls<<24)|slot) for hoisted vals, else UINT32_MAX
  uint8_t *is_dag_blk;  // 1 if conditional branch `blk` requires localized acyclic DAG dispatch
  uint8_t *promote_blk; // 1 if conditional branch `blk` is promoted from if(ANY(m)) to per-lane if(m)
  uint8_t *skip_any;    // 1 if V2_OP_ANY inst id is dead due to C1-C4 promotion
  BddId    lane_pred;   // BDD predicate known TRUE on every lane executing current structured scope
  int      compute_rounds;
  int      share_mr;    // 1 if all non-IMG V2_OP_RESULT_PARTs immediately follow their producer (reuse _tmr1.._tmr15)
  uint32_t tg64_bank;   // uints per ping-pong bank in xchg_[] (24 normally, 10 when LDS > 32576 B)
  // Rank 1 Phase 3/4: binding-time native resource specialization (buffer 1 = NativeRoot)
  const BindPlan     *bp;
  const VariantProof *vp;
  uint32_t           *val_nb_slot; // val -> static NativeSlot index (UINT32_MAX if unbound)
  uint8_t            *elide_inst;  // inst id -> 1 if elided (replaced by direct NativeSlot access)
  int      err;
  char     why[160];
  int      temp_id;
  int     *unwritten;   // counts reads of a question that is not written (skip_any): no text may have one
  uint8_t *view_once;   // SHADER_FORM_VIEW: value -> 1 if it is a view row whose picture handle is fetched where the row is made (e2PlanViewOnce)
  int      lip_hz;      // R86-61 Opt3: mark side-effecting insts with /*R61HZ*/ for gpuc2LateIpSplice
} Emit2;

static inline uint32_t e2NbSlot(const Emit2 *e, V2Val v) {
  return (e->val_nb_slot && v < e->fn->nval) ? e->val_nb_slot[v] : UINT32_MAX;
}
static inline int e2NbIsNull(const Emit2 *e, uint32_t s) {
  return (s != UINT32_MAX && e->vp && e->vp->specialize) ? vproofBit(e->vp->null_mask, s) : 0;
}
static inline int e2NbIsNonNull(const Emit2 *e, uint32_t s) {
  return (s != UINT32_MAX && e->vp && e->vp->specialize) ? vproofBit(e->vp->nonnull_mask, s) : 0;
}
static inline int e2NbKnownVcls(const Emit2 *e, uint32_t s) {
  if (s == UINT32_MAX || !e->vp || !e->vp->specialize) return -1;
  if (vproofBit(e->vp->float_view_mask, s)) return 0;
  if (vproofBit(e->vp->uint_view_mask, s)) return 1;
  if (vproofBit(e->vp->sint_view_mask, s)) return 2;
  return -1;
}
// Facts for our own text (V2_ROW_KEY in access2.h).
static int e2ConstU32(const Emit2 *e, V2Val v, uint32_t *out) {
  if (v >= e->fn->nval || e->fn->def_inst[v] >= e->fn->ninst) return 0;
  const V2Inst *in = &e->fn->insts[e->fn->def_inst[v]];
  if (in->kind != V2_OP_CONST || in->type != V2_T_U32) return 0;
  *out = (uint32_t)in->imm64;
  return 1;
}
// Tells a tool which facts this text could use (tools/shaders/learn_text_facts.py). NULL in the program.
void (*gpuc2FactAsked)(uint32_t bp_slot, uint32_t user_word, uint32_t first_byte, uint32_t bytes);
static void e2Asked(uint32_t slot, uint32_t uw, uint32_t fb, uint64_t bytes) { if (__builtin_expect(gpuc2FactAsked != NULL, 0) && bytes <= 0x3fffff00ull) gpuc2FactAsked(slot, uw, fb, (uint32_t)bytes); }
// The slot is an array of rows, and this load lies inside a row: then an index is in range or the result is 0.
static int e2RowLoad(const Emit2 *e, uint32_t slot, V2Val off, V2Val soff, uint32_t imm, uint32_t bytes) {
  uint32_t o = 0u, s = 0u;
  if (slot >= VARIANT_MAX_SLOTS || !e2ConstU32(e, off, &o) || !e2ConstU32(e, soff, &s) || s) return 0;
  e2Asked(V2_ROW_KEY(slot), 0xffffu, 0u, (uint64_t)o + imm + bytes);
  if (!e->vp || !e->vp->specialize) return 0;
  return (uint64_t)o + imm + bytes <= vproofLookupMinBuf(e->vp, V2_ROW_KEY(slot), 0xffffu, 0u);
}
// A constant read at a fixed place that is known to lie in the buffer. Reads of 3 or more dwords are made four at a time.
static int e2CbInside(const Emit2 *e, uint32_t slot, uint32_t off, uint32_t cnt) {
  if (slot >= VARIANT_MAX_SLOTS) return 0;
  e2Asked(slot, 0xffffu, 0u, (uint64_t)(off & ~3u) + 4u * (cnt > 2u ? (cnt + 3u) & ~3u : cnt));
  if (!e->vp || !e->vp->specialize) return 0;
  return (uint64_t)(off & ~3u) + 4u * (cnt > 2u ? (cnt + 3u) & ~3u : cnt) <= vproofLookupMinBuf(e->vp, (uint16_t)slot, 0xffffu, 0u);
}
// Dwords an element is known to have, for a descriptor of four words loaded from a fixed place behind user[word]; 0 = not known.
static uint32_t e2PlainLoad(const Emit2 *e, const V2Inst *in, uint32_t halves) {
  const V2Func *fn = e->fn;
  uint32_t zero = 0u, uw = 0xffffu;
  if (__builtin_expect(!gpuc2FactAsked, 1) && (!e->vp || !e->vp->specialize || !e->vp->n_min_bufs)) return 0u;
  const V2Val d0 = fn->args[in->arg_off];
  if (d0 >= fn->nval || fn->def_inst[d0] >= fn->ninst) return 0u;
  const V2Inst *ld = &fn->insts[fn->def_inst[d0]];
  if (ld->kind != V2_OP_SMEM_LOAD || ld->dst != d0 || ld->nargs < 2u) return 0u;
  for (uint32_t k = 1u; k < 4u; k++) {
    const V2Val v = fn->args[in->arg_off + k];
    if (v >= fn->nval || fn->def_inst[v] >= fn->ninst) return 0u;
    const V2Inst *r = &fn->insts[fn->def_inst[v]];
    if (r->kind != V2_OP_RESULT_PART || r->aux0 != k || r->nargs < 1u || fn->args[r->arg_off] != d0) return 0u;
  }
  if (!e2ConstU32(e, fn->args[ld->arg_off + 1u], &zero) || zero) return 0u;
  if (ld->aux1 == 0u && (ld->nargs < 3u || !e2ConstU32(e, fn->args[ld->arg_off + 2u], &zero) || zero)) return 0u;
  const V2Val base = fn->args[ld->arg_off];
  const uint32_t p = base < fn->nval ? fn->val_prov[base] : 0u;
  if (!p || p >= fn->nprov) return 0u;
  const V2Prov *pr = &fn->provs[p];
  int64_t off = (int64_t)ld->imm64 + pr->const_off;
  if (pr->kind == V2_PROV_USER_PTR) uw = pr->slot;
  else if (pr->kind == V2_PROV_ADDR_OFF && pr->dyn_val == V2_VAL_NONE && pr->base_prov < fn->nprov && fn->provs[pr->base_prov].kind == V2_PROV_USER_PTR) {
    uw = fn->provs[pr->base_prov].slot;
    off += fn->provs[pr->base_prov].const_off;
  }
  if (uw == 0xffffu || off < 0 || off > 0x7fffffff) return 0u;
  e2Asked(0xfffeu, uw, (uint32_t)(off & ~3ll) | halves, 1u);
  if (!e->vp || !e->vp->specialize) return 0u;
  return vproofLookupMinBuf(e->vp, 0xfffeu, (uint16_t)uw, (uint32_t)(off & ~3ll) | halves);
}
static void e2BuildGuard(char out[256], const char *c0, const char *c1, const char *c2) {
  const char *cs[3] = { c0, c1, c2 };
  size_t pos = 0u;
  out[0] = '\0';
  for (int i = 0; i < 3; i++) {
    if (!cs[i] || !cs[i][0]) continue;
    pos += (size_t)snprintf(out + pos, 256u - pos, "%s%s", pos ? " && " : "", cs[i]);
    if (pos >= 255u) break;
  }
}

static inline unsigned e2SlotClass(const V2Inst *in) {
  if (in->type == V2_T_BOOL) return 1u;
  if (in->type == V2_T_U64) return 2u;
  if (in->type == V2_T_CB) return (in->flags & V2_F_CONST_SPACE) ? 3u : 4u;
  if (in->type == V2_T_WINBASE) return 5u;
  if (in->type == V2_T_RAWBUF) return 6u;
  return 0u;
}

static inline void e2FmtSlotName(uint32_t tag, char buf[64]) {
  static const char *const kPfx[7] = { "u", "b", "q", "cc", "cd", "wb", "bd" };
  unsigned cls = tag >> 24;
  uint32_t idx = tag & 0xffffffu;
  snprintf(buf, 64, "%s%u_", kPfx[cls < 7u ? cls : 0u], idx);
}

static void e2Fail(Emit2 *e, const char *fmt, ...) {
  if (e->err) return;
  e->err = 1;
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(e->why, sizeof e->why, fmt, ap);
  va_end(ap);
}

static const char *e2TypeStr(const V2Inst *in) {
  switch (in->type) {
    case V2_T_BOOL:    return "bool";
    case V2_T_U64:     return "ulong";
    case V2_T_CB:      return (in->flags & V2_F_CONST_SPACE) ? "V2CB_c" : "V2CB_d";
    case V2_T_WINBASE: return "WinBase";
    case V2_T_RAWBUF:  return "V2BD";
    case V2_T_VIEW:    return "uint";
    case V2_T_SAMPLER: return "uint";
    default:           return "uint";
  }
}

static const char *e2CName(char t) {
  return t == 'f' ? "float" : t == 'h' ? "half" : t == 'i' ? "int"
       : t == 'w' ? "ushort" : t == 's' ? "short"
       : (t == 'U' || t == 'D') ? "ulong" : t == 'L' ? "long"
       : t == 'm' ? "bool" : "uint";
}

static int e2Is16(char t) { return t == 'h' || t == 'w' || t == 's'; }

// Format an SSA value reference (inlines small constants cleanly!)
static void e2FmtVal(const Emit2 *e, V2Val v, char buf[64]) {
  if (v >= e->fn->nval) { snprintf(buf, 64, "0u"); return; }
  const V2Inst *in = &e->fn->insts[e->fn->def_inst[v]];
  if (in->kind == V2_OP_CONST) {
    if (in->type == V2_T_BOOL) snprintf(buf, 64, "%s", in->imm64 ? "true" : "false");
    else if (in->type == V2_T_U64) snprintf(buf, 64, "0x%llxul", (unsigned long long)in->imm64);
    else snprintf(buf, 64, "0x%xu", (uint32_t)in->imm64);
    return;
  }
  if (in->kind == V2_OP_ANY && e->unwritten && e->skip_any && e->skip_any[e->fn->def_inst[v]]) ++*e->unwritten;
  if (e->val_slot && e->val_slot[v] != UINT32_MAX) { e2FmtSlotName(e->val_slot[v], buf); return; }
  snprintf(buf, 64, "v%u_", v);
}

// Apply VALU/CMP operand modifiers (sel/sext/abs/neg/type cast) into buf
static void e2FmtModOp(const Emit2 *e, V2Val v, char ty, int neg, int abs_, int sext, int sel, char buf[256]) {
  char raw[64];
  e2FmtVal(e, v, raw);
  if (ty == 'm') { snprintf(buf, 256, "%s", raw); return; }
  if (ty == 'D') {
    char cur[192];
    snprintf(cur, sizeof cur, "%s", raw);
    if (abs_ && neg) snprintf(buf, 256, "((%s & 0x7ffffffffffffffful) ^ 0x8000000000000000ul)", cur);
    else if (abs_)   snprintf(buf, 256, "(%s & 0x7ffffffffffffffful)", cur);
    else if (neg)    snprintf(buf, 256, "(%s ^ 0x8000000000000000ul)", cur);
    else snprintf(buf, 256, "%s", cur);
    return;
  }
  if (ty == 'U' || ty == 'L') {
    if (ty == 'U') snprintf(buf, 256, "%s", raw);
    else snprintf(buf, 256, "as_type<long>(%s)", raw);
    return;
  }
  char cur[192];
  snprintf(cur, sizeof cur, "%s", raw);
  if (e2Is16(ty)) {
    char t1[224];
    if (sel == 5) snprintf(t1, sizeof t1, "ushort(%s >> 16)", cur);
    else if (sel < 4) snprintf(t1, sizeof t1, sext ? "ushort(int(%s << %d) >> 24)" : "ushort(%s >> %d & 0xffu)", cur, sext ? 24 - 8 * sel : 8 * sel);
    else snprintf(t1, sizeof t1, "ushort(%s)", cur);
    char t2[240];
    if (abs_ && neg) snprintf(t2, sizeof t2, "ushort((%s & 0x7fffu) ^ 0x8000u)", t1);
    else if (abs_)   snprintf(t2, sizeof t2, "ushort(%s & 0x7fffu)", t1);
    else if (neg)    snprintf(t2, sizeof t2, "ushort(%s ^ 0x8000u)", t1);
    else snprintf(t2, sizeof t2, "%s", t1);
    snprintf(buf, 256, "as_type<%s>(%s)", e2CName(ty), t2);
    return;
  }
  char t1[208];
  if (sel < 4) snprintf(t1, sizeof t1, sext ? "uint(int(%s << %d) >> 24)" : "(%s >> %d & 0xffu)", cur, sext ? 24 - 8 * sel : 8 * sel);
  else if (sel == 4) snprintf(t1, sizeof t1, sext ? "uint(int(%s << 16) >> 16)" : "(%s & 0xffffu)", cur);
  else if (sel == 5) snprintf(t1, sizeof t1, sext ? "uint(int(%s) >> 16)" : "(%s >> 16)", cur);
  else snprintf(t1, sizeof t1, "%s", cur);
  char t2[232];
  if (abs_ && neg) snprintf(t2, sizeof t2, "((%s & 0x7fffffffu) ^ 0x80000000u)", t1);
  else if (abs_)   snprintf(t2, sizeof t2, "(%s & 0x7fffffffu)", t1);
  else if (neg)    snprintf(t2, sizeof t2, "(%s ^ 0x80000000u)", t1);
  else snprintf(t2, sizeof t2, "%s", t1);
  if (ty == 'u' || ty == 'b') snprintf(buf, 256, "%s", t2);
  else if (ty == 'f') snprintf(buf, 256, "_gF(%s)", t2);
  else snprintf(buf, 256, "as_type<%s>(%s)", e2CName(ty), t2);
}

static void e2EmitLhs(Emit2 *e, const V2Inst *in) {
  if (e->val_slot && in->dst < e->fn->nval && e->val_slot[in->dst] != UINT32_MAX) {
    char sn[64]; e2FmtSlotName(e->val_slot[in->dst], sn);
    textAdd(e->out, "%s = ", sn);
  } else if (e->hoist_val[in->dst]) textAdd(e->out, "v%u_ = ", in->dst);
  else textAdd(e->out, "const %s v%u_ = ", e2TypeStr(in), in->dst);
}

static void e2EmitInst(Emit2 *e, const V2Inst *in);

// Emit expression substituting a/b/c/d/r/scc identifiers from template string
static void e2EmitSubst(Text *out, const char *expr, const char *va, const char *vb, const char *vc, const char *vd, const char *vr, const char *vscc) {
  for (const char *p = expr; *p; p++) {
    int prev = (p > expr) && (isalnum((unsigned char)p[-1]) || p[-1] == '_');
    int next = isalnum((unsigned char)p[1]) || p[1] == '_' || p[1] == '(';
    if (!prev && !strncmp(p, "scc", 3) && !(isalnum((unsigned char)p[3]) || p[3] == '_') && vscc) {
      textAdd(out, "%s", vscc);
      p += 2;
    } else if (!prev && !next && *p == 'a' && va) textAdd(out, "(%s)", va);
    else if (!prev && !next && *p == 'b' && vb) textAdd(out, "(%s)", vb);
    else if (!prev && !next && *p == 'c' && vc) textAdd(out, "(%s)", vc);
    else if (!prev && !next && *p == 'd' && vd) textAdd(out, "(%s)", vd);
    else if (!prev && !next && *p == 'r' && vr) textAdd(out, "(%s)", vr);
    else textAdd(out, "%c", *p);
  }
}

static int e2IsUintTgt(const C *c, unsigned k) { return c->p->export_format[k] == 7 || ((c->uintTargets >> k) & 1u); }
static int e2IsSintTgt(const C *c, unsigned k) { return c->p->export_format[k] == 8 || ((c->sintTargets >> k) & 1u); }

// Decode a compile-time constant raw RDNA2 S# descriptor into an exact Metal `constexpr sampler`
// matching image.c:staticSampler bit-for-bit!
static int e2TryConstSampler(const V2Func *fn, V2Val samp_v, int is_cmp, char out_decl[360], float *out_bias) {
  if (out_bias) *out_bias = 0.0f;
  if (samp_v >= fn->nval) return 0;
  const V2Inst *si = &fn->insts[fn->def_inst[samp_v]];
  if (si->kind != V2_OP_RESOLVE_SAMP || si->nargs < 4u) return 0;
  uint32_t w[4];
  for (uint8_t k = 0; k < 4u; k++) {
    V2Val av = fn->args[si->arg_off + k];
    if (av >= fn->nval) return 0;
    const V2Inst *ci = &fn->insts[fn->def_inst[av]];
    if (ci->kind != V2_OP_CONST || ci->type != V2_T_U32) return 0;
    w[k] = (uint32_t)ci->imm64;
  }
  if ((w[0] | w[1] | w[2] | w[3]) == 0u || w[3] == 0x53230001u) return 0;
  if (((w[1] ^ ~w[0]) | ((w[0] >> 24) ^ 0x5eu) | w[2]) == 0u) return 0; // dynamic handle, not raw S#

  uint32_t bias_bits = w[2] & 0x3fffu;
  if (bias_bits) {
    if (!out_bias) return 0;
    int32_t sb = (int32_t)(bias_bits << 18) >> 18;
    *out_bias = (float)sb / 256.0f;
  }
  static const char *const kAddr[4] = { "repeat", "mirrored_repeat", "clamp_to_edge", "clamp_to_border" };
  static const char *const kCmp[8] = { "never", "less", "equal", "less_equal", "greater", "not_equal", "greater_equal", "always" };
  uint32_t cx = w[0] & 7u, cy = (w[0] >> 3) & 7u, cz = (w[0] >> 6) & 7u;
  uint32_t ax = (cx <= 1u) ? cx : (cx == 6u ? 3u : 2u);
  uint32_t ay = (cy <= 1u) ? cy : (cy == 6u ? 3u : 2u);
  uint32_t az = (cz <= 1u) ? cz : (cz == 6u ? 3u : 2u);
  uint32_t cmp = (w[0] >> 12) & 7u;
  uint32_t aniso = (w[0] >> 9) & 7u;
  uint32_t mag = (w[2] >> 20) & 3u, mn = (w[2] >> 22) & 3u, mip = (w[2] >> 26) & 3u;
  uint32_t bdr = (w[3] >> 30) & 3u;
  uint32_t max_a = (((mn & 2u) || (mag & 2u)) && aniso <= 4u) ? (1u << aniso) : 1u;
  const char *bc = (bdr == 2u) ? "opaque_white" : (bdr == 1u) ? "opaque_black" : "transparent_black";
  const char *mf = (mip == 0u) ? "none" : (mip == 1u) ? "nearest" : "linear";
  float lo = (float)(w[1] & 4095u) / 256.0f, hi = (float)((w[1] >> 12) & 4095u) / 256.0f;
  if (hi < lo) hi = lo;
  if (is_cmp) {
    snprintf(out_decl, 360,
             "constexpr sampler _cs(coord::normalized, s_address::%s, t_address::%s, r_address::%s, "
             "mag_filter::%s, min_filter::%s, mip_filter::%s, max_anisotropy(%u), lod_clamp(%.6ff, %.6ff), "
             "border_color::%s, compare_func::%s);",
             kAddr[ax], kAddr[ay], kAddr[az], (mag & 1u) ? "linear" : "nearest", (mn & 1u) ? "linear" : "nearest",
             mf, max_a, lo, hi, bc, kCmp[cmp & 7u]);
  } else {
    snprintf(out_decl, 360,
             "constexpr sampler _cs(coord::normalized, s_address::%s, t_address::%s, r_address::%s, "
             "mag_filter::%s, min_filter::%s, mip_filter::%s, max_anisotropy(%u), lod_clamp(%.6ff, %.6ff), "
             "border_color::%s);",
             kAddr[ax], kAddr[ay], kAddr[az], (mag & 1u) ? "linear" : "nearest", (mn & 1u) ? "linear" : "nearest",
             mf, max_a, lo, hi, bc);
  }
  return 1;
}

static void e2ImgCo(char dst[96], char abuf[][64], unsigned base, unsigned k, unsigned a16, int is_float) {
  if (!a16) {
    if (is_float) snprintf(dst, 96, "as_type<float>(%s)", abuf[base + k]);
    else snprintf(dst, 96, "%s", abuf[base + k]);
  } else {
    const char *w = abuf[base + k / 2u];
    const char *sh = (k & 1u) ? " >> 16" : "";
    if (is_float) snprintf(dst, 96, "float(as_type<half>(ushort(%s%s)))", w, sh);
    else snprintf(dst, 96, "((%s%s) & 0xffffu)", w, sh);
  }
}

static void e2EmitImgPack(Emit2 *e, const V2Inst *in, int is_gather, int load_cls_d16, const char *dk_expr) {
  const Op *op = &e->c->op[in->aux0];
  const Inst *inst = &op->i;
  unsigned dmask = instField(inst, 8, 4), d16 = instField(inst, 63, 1);
  unsigned nregs = (in->aux1 >> 12) & 0xfu;
  int has_old_d16 = (in->aux1 & 0x200u) != 0u;
  if (nregs == 0u) return;
  unsigned ch_idx[4], nch = 0u;
  if (is_gather) { for (unsigned k = 0; k < 4u; k++) ch_idx[nch++] = k; }
  else { for (unsigned k = 0; k < 4u; k++) if ((dmask >> k) & 1u) ch_idx[nch++] = k; }
  if (!d16) {
    if (is_gather || dmask == 0xfu) {
      textAdd(e->out, "const uint4 _ip%u = _ir%u;\n", in->dst, in->dst);
    } else {
      char chs[4][24];
      for (unsigned k = 0; k < 4u; k++) {
        if (k < nch) snprintf(chs[k], 24, "_ir%u.%c", in->dst, "xyzw"[ch_idx[k]]);
        else snprintf(chs[k], 24, "0u");
      }
      textAdd(e->out, "const uint4 _ip%u = uint4(%s, %s, %s, %s);\n", in->dst, chs[0], chs[1], chs[2], chs[3]);
    }
  } else {
    char old_b[64] = "0u";
    if (has_old_d16) e2FmtVal(e, e->fn->args[in->arg_off + in->nargs - 2u], old_b);
    int tid = ++e->temp_id;
    if (load_cls_d16) textAdd(e->out, "const uint _dk%d = %s;\n", tid, dk_expr);
    char pk[4][128];
    for (unsigned k = 0; k < 4u; k++) snprintf(pk[k], 128, "0u");
    for (unsigned k = 0; k < nch; k += 2u) {
      char c0 = "xyzw"[ch_idx[k]];
      if (k + 1u < nch) {
        char c1 = "xyzw"[ch_idx[k + 1u]];
        if (load_cls_d16) snprintf(pk[k / 2u], 128, "g_image16_cls2(_dk%d, _ir%u.%c, _ir%u.%c)", tid, in->dst, c0, in->dst, c1);
        else snprintf(pk[k / 2u], 128, "as_type<uint>(half2(as_type<float>(_ir%u.%c), as_type<float>(_ir%u.%c)))", in->dst, c0, in->dst, c1);
      } else {
        if (load_cls_d16) snprintf(pk[k / 2u], 128, "((%s & 0xffff0000u) | g_image16_cls(_dk%d, _ir%u.%c))", old_b, tid, in->dst, c0);
        else snprintf(pk[k / 2u], 128, "((%s & 0xffff0000u) | uint(as_type<ushort>(half(as_type<float>(_ir%u.%c)))))", old_b, in->dst, c0);
      }
    }
    textAdd(e->out, "const uint4 _ip%u = uint4(%s, %s, %s, %s);\n", in->dst, pk[0], pk[1], pk[2], pk[3]);
  }
  e2EmitLhs(e, in);
  textAdd(e->out, "_ip%u.x;\n", in->dst);
}

static void e2EmitImgLoadCall(Emit2 *e, const V2Inst *in, unsigned dim, const char *tx_expr,
                              const char *vr_expr, const char *kc_expr, const char *uf, int is_float_arm) {
  const Op *op = &e->c->op[in->aux0];
  const Inst *inst = &op->i;
  const char *nm = inst->row->name;
  int has_mip = !strcmp(nm, "image_load_mip");
  unsigned a16 = instField(inst, 62, 1);
  int has_samp = (in->aux1 & 0x100u) != 0u;
  unsigned naddr = in->aux1 & 0xffu;
  unsigned ncoord = (dim == 0u) ? 1u : (dim == 1u || dim == 4u) ? 2u : 3u;
  uint32_t addr_base = in->arg_off + (has_samp ? 2u : 1u);
  char abuf[16][64];
  for (unsigned k = 0; k < naddr && k < 16u; k++) e2FmtVal(e, e->fn->args[addr_base + k], abuf[k]);
  char cx[96], cy[96] = "", cz[96] = "", ml[96] = "0u";
  e2ImgCo(cx, abuf, 0u, 0u, a16, 0);
  if (ncoord > 1u) e2ImgCo(cy, abuf, 0u, 1u, a16, 0);
  if (ncoord > 2u) e2ImgCo(cz, abuf, 0u, 2u, a16, 0);
  if (has_mip) e2ImgCo(ml, abuf, 0u, ncoord, a16, 0);

  if (is_float_arm) {
    if (dim == 0u) textAdd(e->out, "    _ir%u = v2_read1(%s, %s);\n", in->dst, tx_expr, cx);
    else if (dim == 1u) {
      if (has_mip) textAdd(e->out, "    _ir%u = v2_read2(%s, uint2(%s, %s), %s);\n", in->dst, tx_expr, cx, cy, ml);
      else textAdd(e->out, "    _ir%u = v2_read2_0(%s, uint2(%s, %s));\n", in->dst, tx_expr, cx, cy);
    } else if (dim == 2u) {
      if (has_mip) textAdd(e->out, "    _ir%u = v2_read3(%s, uint3(%s, %s, %s), %s);\n", in->dst, tx_expr, cx, cy, cz, ml);
      else textAdd(e->out, "    _ir%u = v2_read3_0(%s, uint3(%s, %s, %s));\n", in->dst, tx_expr, cx, cy, cz);
    } else if (dim == 3u) {
      if (has_mip) textAdd(e->out, "    _ir%u = v2_readc(%s, uint2(%s, %s), %s, %s);\n", in->dst, tx_expr, cx, cy, cz, ml);
      else textAdd(e->out, "    _ir%u = v2_readc_0(%s, uint2(%s, %s), %s);\n", in->dst, tx_expr, cx, cy, cz);
    } else if (dim == 4u) {
      textAdd(e->out, "    _ir%u = v2_read1a(%s, %s, %s);\n", in->dst, tx_expr, cx, cy);
    } else {
      if (has_mip) textAdd(e->out, "    _ir%u = v2_read2a(%s, uint2(%s, %s), %s, %s);\n", in->dst, tx_expr, cx, cy, cz, ml);
      else textAdd(e->out, "    _ir%u = v2_read2a_0(%s, uint2(%s, %s), %s);\n", in->dst, tx_expr, cx, cy, cz);
    }
  } else {
    if (dim == 0u) textAdd(e->out, "    _ir%u = g_load1%s_i(%s, %s, %s, env);\n", in->dst, uf, vr_expr, kc_expr, cx);
    else if (dim == 1u) {
      if (has_mip) textAdd(e->out, "    _ir%u = g_load2%s_i(%s, %s, uint2(%s, %s), %s, env);\n", in->dst, uf, vr_expr, kc_expr, cx, cy, ml);
      else textAdd(e->out, "    _ir%u = g_load2_0%s_i(%s, %s, uint2(%s, %s), env);\n", in->dst, uf, vr_expr, kc_expr, cx, cy);
    } else if (dim == 2u) {
      if (has_mip) textAdd(e->out, "    _ir%u = g_load3%s_i(%s, %s, uint3(%s, %s, %s), %s, env);\n", in->dst, uf, vr_expr, kc_expr, cx, cy, cz, ml);
      else textAdd(e->out, "    _ir%u = g_load3_0%s_i(%s, %s, uint3(%s, %s, %s), env);\n", in->dst, uf, vr_expr, kc_expr, cx, cy, cz);
    } else if (dim == 3u) {
      if (has_mip) textAdd(e->out, "    _ir%u = g_loadc%s_i(%s, %s, uint2(%s, %s), %s, %s, env);\n", in->dst, uf, vr_expr, kc_expr, cx, cy, cz, ml);
      else textAdd(e->out, "    _ir%u = g_loadc_0%s_i(%s, %s, uint2(%s, %s), %s, env);\n", in->dst, uf, vr_expr, kc_expr, cx, cy, cz);
    } else if (dim == 4u) {
      textAdd(e->out, "    _ir%u = g_load1a%s_i(%s, %s, %s, %s, env);\n", in->dst, uf, vr_expr, kc_expr, cx, cy);
    } else {
      if (has_mip) textAdd(e->out, "    _ir%u = g_load2a%s_i(%s, %s, uint2(%s, %s), %s, %s, env);\n", in->dst, uf, vr_expr, kc_expr, cx, cy, cz, ml);
      else textAdd(e->out, "    _ir%u = g_load2a_0%s_i(%s, %s, uint2(%s, %s), %s, env);\n", in->dst, uf, vr_expr, kc_expr, cx, cy, cz);
    }
  }
}

static void e2EmitImgSampleBody(Emit2 *e, const V2Inst *in, unsigned dim, V2Val samp_v,
                                int is_cs, float sbias, const char *smref, const char *tx_expr) {
  const Op *op = &e->c->op[in->aux0];
  const Inst *inst = &op->i;
  const char *nm = inst->row->name;
  unsigned a16 = instField(inst, 62, 1);
  int has_samp = (in->aux1 & 0x100u) != 0u;
  unsigned naddr = in->aux1 & 0xffu;
  unsigned ncoord = (dim == 0u) ? 1u : (dim == 1u || dim == 4u) ? 2u : 3u;
  uint32_t addr_base = in->arg_off + (has_samp ? 2u : 1u);
  char abuf[16][64];
  for (unsigned k = 0; k < naddr && k < 16u; k++) e2FmtVal(e, e->fn->args[addr_base + k], abuf[k]);
  int mo = 0, mb = 0, md = 0, ml = 0, mlz = 0, mcl = 0;
  for (const char *p = nm + 12; *p;) {
    if (!strncmp(p, "_lz", 3)) { mlz = 1; p += 3; }
    else if (!strncmp(p, "_cl", 3)) { mcl = 1; p += 3; }
    else if (!strncmp(p, "_c", 2)) { p += 2; }
    else if (!strncmp(p, "_b", 2)) { mb = 1; p += 2; }
    else if (!strncmp(p, "_d", 2)) { md = 1; p += 2; }
    else if (!strncmp(p, "_l", 2)) { ml = 1; p += 2; }
    else if (!strncmp(p, "_o", 2)) { mo = 1; p += 2; }
    else break;
  }
  unsigned at = 0u;
  unsigned o_idx = at; if (mo) at++;
  unsigned b_idx = at; if (mb) at++;
  unsigned d_idx = at;
  if (md) at += (dim == 0u || dim == 4u) ? 2u : (dim == 2u) ? 6u : 4u;
  char cx[96], cy[96] = "", cz[96] = "", clod[96] = "";
  e2ImgCo(cx, abuf, at, 0u, a16, 1);
  if (ncoord > 1u) e2ImgCo(cy, abuf, at, 1u, a16, 1);
  if (ncoord > 2u) e2ImgCo(cz, abuf, at, 2u, a16, 1);
  if (ml || mcl) e2ImgCo(clod, abuf, at, ncoord, a16, 1);

  int tid = ++e->temp_id;
  char offs[64] = "";
  if (mo) {
    textAdd(e->out, "  int2 _so%d = int2(int(%s << 26) >> 26, int(%s << 18) >> 26);\n", tid, abuf[o_idx], abuf[o_idx]);
    snprintf(offs, sizeof offs, ", _so%d", tid);
  }
  char bias_e[192] = "";
  if (mb) {
    if (a16) snprintf(bias_e, sizeof bias_e, "float(as_type<half>(ushort(%s)))", abuf[b_idx]);
    else snprintf(bias_e, sizeof bias_e, "as_type<float>(%s)", abuf[b_idx]);
  }
  if (sbias != 0.0f) {
    char tmpb[224];
    if (bias_e[0]) snprintf(tmpb, sizeof tmpb, "((%s) + %.6ff)", bias_e, sbias);
    else snprintf(tmpb, sizeof tmpb, "%.6ff", sbias);
    snprintf(bias_e, sizeof bias_e, "%s", tmpb);
  }
  if (!is_cs && !mlz && !ml && e2NbSlot(e, samp_v) == UINT32_MAX) {
    const V2Inst *si = &e->fn->insts[e->fn->def_inst[samp_v]];
    if (si->kind == V2_OP_RESOLVE_SAMP && si->nargs >= 4u) {
      V2Val w2v = e->fn->args[si->arg_off + 2u];
      uint32_t w2c = 0;
      int w2_zero = (w2v < e->fn->nval && e->fn->insts[e->fn->def_inst[w2v]].kind == V2_OP_CONST &&
                     ((w2c = (uint32_t)e->fn->insts[e->fn->def_inst[w2v]].imm64), (w2c & 0x3fffu) == 0u));
      if (!w2_zero) {
        char w2b[64], tmpb[240];
        e2FmtVal(e, w2v, w2b);
        if (bias_e[0]) snprintf(tmpb, sizeof tmpb, "((%s) + g_raw_bias(%s))", bias_e, w2b);
        else snprintf(tmpb, sizeof tmpb, "g_raw_bias(%s)", w2b);
        snprintf(bias_e, sizeof bias_e, "%s", tmpb);
      }
    }
  }
  if (dim == 3u) textAdd(e->out, "  Cube _cq%d = g_cube(%s, %s, %s);\n", tid, cx, cy, cz);
  char lod_arg[384] = "";
  if (dim != 0u && dim != 4u) {
    if (mlz) snprintf(lod_arg, sizeof lod_arg, ", level(0.0f)");
    else if (ml) snprintf(lod_arg, sizeof lod_arg, ", level(%s)", clod);
    else if (md) {
      static const char *const kGrad[6] = {"", "gradient2d", "gradient3d", "gradientcube", "", "gradient2d"};
      char dx[160] = "", dy[160] = "";
      if (dim == 1u || dim == 5u) {
        snprintf(dx, sizeof dx, "float2(as_type<float>(%s), as_type<float>(%s))", abuf[d_idx], abuf[d_idx + 1u]);
        snprintf(dy, sizeof dy, "float2(as_type<float>(%s), as_type<float>(%s))", abuf[d_idx + 2u], abuf[d_idx + 3u]);
      } else if (dim == 2u) {
        snprintf(dx, sizeof dx, "float3(as_type<float>(%s), as_type<float>(%s), as_type<float>(%s))", abuf[d_idx], abuf[d_idx + 1u], abuf[d_idx + 2u]);
        snprintf(dy, sizeof dy, "float3(as_type<float>(%s), as_type<float>(%s), as_type<float>(%s))", abuf[d_idx + 3u], abuf[d_idx + 4u], abuf[d_idx + 5u]);
      } else if (dim == 3u) {
        snprintf(dx, sizeof dx, "g_face(_cq%d.face, 2.0f * as_type<float>(%s), 2.0f * as_type<float>(%s), 0.0f)", tid, abuf[d_idx], abuf[d_idx + 1u]);
        snprintf(dy, sizeof dy, "g_face(_cq%d.face, 2.0f * as_type<float>(%s), 2.0f * as_type<float>(%s), 0.0f)", tid, abuf[d_idx + 2u], abuf[d_idx + 3u]);
      }
      if (bias_e[0]) {
        textAdd(e->out, "  float _sb%d = exp2(%s);\n", tid, bias_e);
        char tx[192], ty[192];
        snprintf(tx, sizeof tx, "(%s) * _sb%d", dx, tid);
        snprintf(ty, sizeof ty, "(%s) * _sb%d", dy, tid);
        snprintf(dx, sizeof dx, "%s", tx);
        snprintf(dy, sizeof dy, "%s", ty);
      }
      if (mcl) snprintf(lod_arg, sizeof lod_arg, ", %s(%s, %s), min_lod_clamp(%s)", kGrad[dim], dx, dy, clod);
      else snprintf(lod_arg, sizeof lod_arg, ", %s(%s, %s)", kGrad[dim], dx, dy);
    } else if (bias_e[0]) {
      if (mcl) snprintf(lod_arg, sizeof lod_arg, ", bias(%s), min_lod_clamp(%s)", bias_e, clod);
      else snprintf(lod_arg, sizeof lod_arg, ", bias(%s)", bias_e);
    } else if (mcl) {
      snprintf(lod_arg, sizeof lod_arg, ", min_lod_clamp(%s)", clod);
    }
  }
  char pstr[256];
  if (dim == 0u) snprintf(pstr, sizeof pstr, "%s", cx);
  else if (dim == 1u) snprintf(pstr, sizeof pstr, "float2(%s, %s)", cx, cy);
  else if (dim == 2u) snprintf(pstr, sizeof pstr, "float3(%s, %s, %s)", cx, cy, cz);
  else if (dim == 3u) snprintf(pstr, sizeof pstr, "_cq%d.dir, _cq%d.layer", tid, tid);
  else if (dim == 4u) snprintf(pstr, sizeof pstr, "%s, g_layer(%s)", cx, cy);
  else snprintf(pstr, sizeof pstr, "float2(%s, %s), g_layer(%s)", cx, cy, cz);
  textAdd(e->out, "  _ir%u = as_type<uint4>(%s.sample(%s, %s%s%s));\n", in->dst, tx_expr, smref, pstr, lod_arg, offs);
}

static void e2EmitImgGatherCall(Emit2 *e, const V2Inst *in, unsigned dim, const char *smref,
                                const char *tx_expr, const char *vr_expr, const char *kc_expr, const char *uf, int is_float_arm) {
  const Op *op = &e->c->op[in->aux0];
  const Inst *inst = &op->i;
  const char *nm = inst->row->name;
  unsigned dmask = instField(inst, 8, 4), a16 = instField(inst, 62, 1);
  int has_samp = (in->aux1 & 0x100u) != 0u;
  unsigned naddr = in->aux1 & 0xffu;
  unsigned ncoord = (dim == 1u) ? 2u : 3u;
  uint32_t addr_base = in->arg_off + (has_samp ? 2u : 1u);
  char abuf[16][64];
  for (unsigned k = 0; k < naddr && k < 16u; k++) e2FmtVal(e, e->fn->args[addr_base + k], abuf[k]);
  int mo = 0;
  for (const char *p = nm + 13; *p;) {
    if (!strncmp(p, "_lz", 3) || !strncmp(p, "_cl", 3)) p += 3;
    else if (!strncmp(p, "_o", 2)) { mo = 1; p += 2; }
    else if (!strncmp(p, "_c", 2) || !strncmp(p, "_b", 2) || !strncmp(p, "_d", 2) || !strncmp(p, "_l", 2)) p += 2;
    else break;
  }
  unsigned at = mo ? 1u : 0u;
  char cx[96], cy[96] = "", cz[96] = "";
  e2ImgCo(cx, abuf, at, 0u, a16, 1);
  e2ImgCo(cy, abuf, at, 1u, a16, 1);
  if (ncoord > 2u) e2ImgCo(cz, abuf, at, 2u, a16, 1);
  unsigned ch = (dmask & 1u) ? 0u : (dmask & 2u) ? 1u : (dmask & 4u) ? 2u : 3u;
  static const char *const kCompCh[] = {"x", "y", "z", "w"};
  int tid = ++e->temp_id;
  char offarg[96] = "int2(0)";
  if (mo) {
    textAdd(e->out, "    int2 _go%d = int2(int(%s << 26) >> 26, int(%s << 18) >> 26);\n", tid, abuf[0], abuf[0]);
    snprintf(offarg, sizeof offarg, "_go%d", tid);
  }
  if (is_float_arm) {
    if (dim == 1u)
      textAdd(e->out, "    _ir%u = as_type<uint4>(%s.gather(%s, float2(%s, %s), %s, component::%s));\n",
              in->dst, tx_expr, smref, cx, cy, offarg, kCompCh[ch]);
    else
      textAdd(e->out, "    _ir%u = as_type<uint4>(%s.gather(%s, float2(%s, %s), g_layer(%s), %s, component::%s));\n",
              in->dst, tx_expr, smref, cx, cy, cz, offarg, kCompCh[ch]);
  } else {
    if (dim == 1u)
      textAdd(e->out, "    _ir%u = v2_gath2_%s_i%s(%s, %s, %s, float2(%s, %s), %s, env);\n",
              in->dst, kCompCh[ch], uf, vr_expr, kc_expr, smref, cx, cy, offarg);
    else
      textAdd(e->out, "    _ir%u = v2_gath2a_%s_i%s(%s, %s, %s, float2(%s, %s), g_layer(%s), %s, env);\n",
              in->dst, kCompCh[ch], uf, vr_expr, kc_expr, smref, cx, cy, cz, offarg);
  }
}

typedef struct {
  uint8_t bkind; // 1=load, 2=sample, 3=gather
  uint8_t dim;
  V2Val view_v, samp_v, exec_v;
} E2ImgKey;

static int e2ClassifyImgBatch(const Emit2 *e, const V2Inst *in, E2ImgKey *out) {
  if ((in->flags & (V2_F_DEAD | V2_F_SIDE_FX)) || in->kind != V2_OP_IMG_OP || in->nargs < 2u) return 0;
  const Op *op = &e->c->op[in->aux0];
  const Inst *inst = &op->i;
  const char *nm = inst->row->name;
  unsigned dim = instField(inst, 3, 3);
  if (dim >= 6u) return 0;
  int has_samp = (in->aux1 & 0x100u) != 0u;
  V2Val view_v = e->fn->args[in->arg_off];
  V2Val samp_v = has_samp ? e->fn->args[in->arg_off + 1u] : V2_VAL_NONE;
  V2Val exec_v = e->fn->args[in->arg_off + in->nargs - 1u];
  int exec_known = (e->lane_pred != BDD_TRUE && exec_v < e->fn->nval && e->fn->val_bdd[exec_v] != BDD_NONE &&
                    bddImplies(&e->fn->bdd, e->lane_pred, e->fn->val_bdd[exec_v]));
  V2Val eff_ex = exec_known ? V2_VAL_NONE : exec_v;

  if (!strcmp(nm, "image_load") || !strcmp(nm, "image_load_mip")) {
    *out = (E2ImgKey){ 1u, (uint8_t)dim, view_v, V2_VAL_NONE, eff_ex };
    return 1;
  }
  int is_gather = !strncmp(nm, "image_gather4", 13);
  int is_sample = !strncmp(nm, "image_sample", 12);
  if (!is_gather && !is_sample) return 0;
  int mc = 0, md = 0, ml = 0, mlz = 0;
  for (const char *p = nm + (is_gather ? 13 : 12); *p;) {
    if (!strncmp(p, "_lz", 3)) { mlz = 1; p += 3; }
    else if (!strncmp(p, "_cl", 3)) { p += 3; }
    else if (!strncmp(p, "_c", 2)) { mc = 1; p += 2; }
    else if (!strncmp(p, "_b", 2)) { p += 2; }
    else if (!strncmp(p, "_d", 2)) { md = 1; p += 2; }
    else if (!strncmp(p, "_l", 2)) { ml = 1; p += 2; }
    else if (!strncmp(p, "_o", 2)) { p += 2; }
    else break;
  }
  if (mc) return 0;
  if (is_gather) {
    if (ml || (dim != 1u && dim != 5u)) return 0;
    *out = (E2ImgKey){ 3u, (uint8_t)dim, view_v, samp_v, eff_ex };
    return 1;
  }
  int implicit = !ml && !mlz && !md;
  if (implicit && (e->c->p->stage == GPU_COMPUTE ||
                   e->fn->insts[e->fn->def_inst[view_v]].uni < V2_UNI_SIMD32 ||
                   e->fn->insts[e->fn->def_inst[samp_v]].uni < V2_UNI_SIMD32)) return 0;
  *out = (E2ImgKey){ 2u, (uint8_t)dim, view_v, samp_v, implicit ? V2_VAL_NONE : eff_ex };
  return 1;
}

// Bit 1: the row was written with its handle; bit 2: a read uses that handle. A read without the row's handle would see no picture, so such a text is refused at the end.
static int e2ViewOnce(const Emit2 *e, V2Val v, unsigned what) {
  if (!e->view_once || v >= e->fn->nval || !e->view_once[v]) return 0;
  e->view_once[v] |= (uint8_t)what; return 1;
}

// SHADER_FORM_VIEW: a picture that several reads take from the view table by the same row has its handle fetched once, where the row is made. Otherwise each read fetches it behind its own question, and the compiler
// can't take that out of a march. Exact: the row is one value that every read sees (its definition comes before each of them on every way), it is 0 or a row of the table (v2_view_fast_u), and nobody writes the table
// during a dispatch, which is why the text reads it as constant memory anyway. A lane that is off fetches a handle and drops it. Only reads that name the level themselves; gathers and loads need more of the row than the handle.
static void e2PlanViewOnce(Emit2 *e) {
  const V2Func *fn = e->fn;
  if (fn->c->p->stage != GPU_COMPUTE || !(fn->c->p->forms & SHADER_FORM_VIEW)) return;
  uint8_t *n = (uint8_t *)calloc(fn->nval ? fn->nval : 1u, 1u);
  if (!n) return;
  for (uint32_t i = 0; i < fn->ninst; i++) {
    const V2Inst *in = &fn->insts[i]; E2ImgKey k;
    if ((in->flags & V2_F_DEAD) || !fn->blocks[in->block].reachable || !e2ClassifyImgBatch(e, in, &k) || k.bkind != 2u || k.view_v >= fn->nval) continue;
    const V2Inst *d = &fn->insts[fn->def_inst[k.view_v]];
    if (d->kind == V2_OP_RESOLVE_VIEW && d->uni >= V2_UNI_SIMD32 && e2NbSlot(e, k.view_v) == UINT32_MAX && n[k.view_v] < 2u) n[k.view_v]++;
  }
  unsigned some = 0;
  for (uint32_t v = 0; v < fn->nval; v++) { n[v] = n[v] == 2u; if (n[v]) { textAdd(e->out, "ulong _vh%u = 0ul;\n", v); some++; } }
  if (some) e->view_once = n; else free(n);
}

static void e2EmitImgBatch(Emit2 *e, const V2Inst **batch, uint32_t nb, const E2ImgKey *key) {
  static const char *const kDim[] = {"1d", "2d", "3d", "cube_array", "1d_array", "2d_array"};
  unsigned dim = key->dim;
  char vbuf[64], sbuf[64] = "", ebuf[64] = "";
  e2FmtVal(e, key->view_v, vbuf);
  int has_samp = (key->bkind != 1u);
  if (has_samp) e2FmtVal(e, key->samp_v, sbuf);
  if (key->exec_v != V2_VAL_NONE) e2FmtVal(e, key->exec_v, ebuf);
  int view_unif = (e->fn->insts[e->fn->def_inst[key->view_v]].uni >= V2_UNI_SIMD32);
  int samp_unif = has_samp && (e->fn->insts[e->fn->def_inst[key->samp_v]].uni >= V2_UNI_SIMD32);
  const char *vtab = view_unif ? "VIEWS_U" : "VIEWS";
  const char *stab = samp_unif ? "SAMPLERS_U" : "SAMPLERS";
  const char *qsp = view_unif ? "constant" : "device const";
  const char *ssp = samp_unif ? "constant" : "device const";
  const char *uf = view_unif ? "_u" : "";
  const char *eg = (key->exec_v == V2_VAL_NONE) ? "" : ebuf;
  const char *eand = (key->exec_v == V2_VAL_NONE) ? "" : " && ";
  int tid = ++e->temp_id;

  // Capture view class before outputs can reuse vbuf's register slot (for d16 loads/gathers)
  int need_dk = 0;
  if (key->bkind == 1u || key->bkind == 3u) {
    for (uint32_t b = 0; b < nb; b++) {
      if (instField(&e->c->op[batch[b]->aux0].i, 63, 1)) { need_dk = 1; break; }
    }
  }
  char dk_expr[48] = "0u";
  if (need_dk) {
    textAdd(e->out, "uint _bdk%d = 0u;\n", tid);
    snprintf(dk_expr, sizeof dk_expr, "_bdk%d", tid);
  }
  for (uint32_t b = 0; b < nb; b++) textAdd(e->out, "uint4 _ir%u = uint4(0u);\n", batch[b]->dst);

  char vr_expr[32], kc_expr[32], tx_expr[32];
  snprintf(vr_expr, sizeof vr_expr, "_vr%d", tid);
  snprintf(kc_expr, sizeof kc_expr, "_kc%d", tid);
  snprintf(tx_expr, sizeof tx_expr, "_tx%d", tid);

  uint32_t vs = e2NbSlot(e, key->view_v);
  uint32_t ss = has_samp ? e2NbSlot(e, key->samp_v) : UINT32_MAX;

  if (vs != UINT32_MAX) {
    int any_fb = 0;
    for (uint32_t b = 0; b < nb; b++) {
      const Inst *bi = &e->c->op[batch[b]->aux0].i;
      if (instField(bi, 21, 1) || instField(bi, 22, 1)) { any_fb = 1; break; }
    }
    if (e2NbIsNull(e, vs) && !any_fb) {
      for (uint32_t b = 0; b < nb; b++) {
        e2EmitImgPack(e, batch[b], key->bkind == 3u ? 1 : 0, key->bkind != 2u ? 1 : 0, "0u");
      }
      return;
    }
    char vcond[96] = "";
    if (!e2NbIsNonNull(e, vs)) snprintf(vcond, sizeof vcond, "ns_[%u].address_or_read_id != 0ul", vs);

    if (key->bkind == 1u) {
      char gcond[256];
      e2BuildGuard(gcond, eg, vcond, NULL);
      if (gcond[0]) textAdd(e->out, "if (%s) {\n", gcond);
      else textAdd(e->out, "{\n");
      int kcls = e2NbKnownVcls(e, vs);
      if (kcls == 0) {
        textAdd(e->out, "  device const texture%s<float> &_tx%d = *(device const texture%s<float> *)&ns_[%u].address_or_read_id;\n",
                kDim[dim], tid, kDim[dim], vs);
        for (uint32_t b = 0; b < nb; b++) e2EmitImgLoadCall(e, batch[b], dim, tx_expr, vr_expr, kc_expr, "_u", 1);
      } else {
        if (kcls == 1 || kcls == 2)
          textAdd(e->out, "  const uint _vr%d = ns_[%u].generation, _kc%d = %uu;\n", tid, vs, tid, (unsigned)kcls);
        else
          textAdd(e->out, "  const uint _vr%d = ns_[%u].generation, _kc%d = (ns_[%u].flags >> 12) & 3u;\n", tid, vs, tid, vs);
        if (need_dk) textAdd(e->out, "  _bdk%d = _kc%d;\n", tid, tid);
        if (kcls == 1 || kcls == 2) {
          for (uint32_t b = 0; b < nb; b++) e2EmitImgLoadCall(e, batch[b], dim, tx_expr, vr_expr, kc_expr, "_u", 0);
        } else {
          textAdd(e->out, "  if (__builtin_expect(_kc%d == 0u, 1)) {\n", tid);
          textAdd(e->out, "    device const texture%s<float> &_tx%d = *(device const texture%s<float> *)&ns_[%u].address_or_read_id;\n",
                  kDim[dim], tid, kDim[dim], vs);
          for (uint32_t b = 0; b < nb; b++) e2EmitImgLoadCall(e, batch[b], dim, tx_expr, vr_expr, kc_expr, "_u", 1);
          textAdd(e->out, "  } else {\n");
          for (uint32_t b = 0; b < nb; b++) e2EmitImgLoadCall(e, batch[b], dim, tx_expr, vr_expr, kc_expr, "_u", 0);
          textAdd(e->out, "  }\n");
        }
      }
      textAdd(e->out, "}\n");
      for (uint32_t b = 0; b < nb; b++) e2EmitImgPack(e, batch[b], 0, 1, kcls == 0 ? "0u" : dk_expr);
      return;
    }

    float sbias = 0.0f;
    char cs_decl[360] = "";
    int is_cs = e2TryConstSampler(e->fn, key->samp_v, 0, cs_decl, &sbias);
    char scond[96] = "";
    if (!is_cs) {
      if (ss != UINT32_MAX) {
        if (!e2NbIsNonNull(e, ss)) snprintf(scond, sizeof scond, "(ns_[%u].flags & 4u) != 0u", ss);
      } else {
        snprintf(scond, sizeof scond, "%s != 0u", sbuf);
      }
    }
    char gcond[256];
    e2BuildGuard(gcond, eg, vcond, scond);
    if (gcond[0]) textAdd(e->out, "if (%s) {\n", gcond);
    else textAdd(e->out, "{\n");
    if (is_cs) textAdd(e->out, "  %s\n", cs_decl);
    else if (ss != UINT32_MAX) textAdd(e->out, "  device const sampler &_sm%d = *(device const sampler *)&ns_[%u].address_or_read_id;\n", tid, ss);
    else textAdd(e->out, "  %s sampler &_sm%d = *(%s sampler *)&%s[%s].sampler;\n", ssp, tid, ssp, stab, sbuf);
    char smbuf[32];
    const char *smref = is_cs ? "_cs" : (snprintf(smbuf, sizeof smbuf, "_sm%d", tid), smbuf);
    if (key->bkind == 2u) {
      textAdd(e->out, "  device const texture%s<float> &_tx%d = *(device const texture%s<float> *)&ns_[%u].address_or_read_id;\n",
              kDim[dim], tid, kDim[dim], vs);
      for (uint32_t b = 0; b < nb; b++)
        e2EmitImgSampleBody(e, batch[b], dim, key->samp_v, is_cs, sbias, smref, tx_expr);
      textAdd(e->out, "}\n");
      for (uint32_t b = 0; b < nb; b++) e2EmitImgPack(e, batch[b], 0, 0, "0u");
      return;
    } else {
      int kcls = e2NbKnownVcls(e, vs);
      if (kcls == 0) {
        textAdd(e->out, "  device const texture%s<float> &_tx%d = *(device const texture%s<float> *)&ns_[%u].address_or_read_id;\n",
                kDim[dim], tid, kDim[dim], vs);
        for (uint32_t b = 0; b < nb; b++) e2EmitImgGatherCall(e, batch[b], dim, smref, tx_expr, vr_expr, kc_expr, "_u", 1);
      } else {
        if (kcls == 1 || kcls == 2)
          textAdd(e->out, "  const uint _vr%d = ns_[%u].generation, _kc%d = %uu;\n", tid, vs, tid, (unsigned)kcls);
        else
          textAdd(e->out, "  const uint _vr%d = ns_[%u].generation, _kc%d = (ns_[%u].flags >> 12) & 3u;\n", tid, vs, tid, vs);
        if (need_dk) textAdd(e->out, "  _bdk%d = _kc%d;\n", tid, tid);
        if (kcls == 1 || kcls == 2) {
          for (uint32_t b = 0; b < nb; b++) e2EmitImgGatherCall(e, batch[b], dim, smref, tx_expr, vr_expr, kc_expr, "_u", 0);
        } else {
          textAdd(e->out, "  if (__builtin_expect(_kc%d == 0u, 1)) {\n", tid);
          textAdd(e->out, "    device const texture%s<float> &_tx%d = *(device const texture%s<float> *)&ns_[%u].address_or_read_id;\n",
                  kDim[dim], tid, kDim[dim], vs);
          for (uint32_t b = 0; b < nb; b++) e2EmitImgGatherCall(e, batch[b], dim, smref, tx_expr, vr_expr, kc_expr, "_u", 1);
          textAdd(e->out, "  } else {\n");
          for (uint32_t b = 0; b < nb; b++) e2EmitImgGatherCall(e, batch[b], dim, smref, tx_expr, vr_expr, kc_expr, "_u", 0);
          textAdd(e->out, "  }\n");
        }
      }
      textAdd(e->out, "}\n");
      for (uint32_t b = 0; b < nb; b++) e2EmitImgPack(e, batch[b], 1, 1, kcls == 0 ? "0u" : dk_expr);
      return;
    }
  }

  if (key->bkind == 1u) {
    textAdd(e->out, "if (%s%s%s != 0u && %s[%s].read != 0ul) {\n", eg, eand, vbuf, vtab, vbuf);
    textAdd(e->out, "  const uint _vr%d = %s, _kc%d = v2_vcls(%s[_vr%d].word1);\n", tid, vbuf, tid, vtab, tid);
    if (need_dk) textAdd(e->out, "  _bdk%d = _kc%d;\n", tid, tid);
    textAdd(e->out, "  if (__builtin_expect(_kc%d == 0u, 1)) {\n", tid);
    textAdd(e->out, "    %s texture%s<float> &_tx%d = *(%s texture%s<float> *)&%s[_vr%d].read;\n",
            qsp, kDim[dim], tid, qsp, kDim[dim], vtab, tid);
    for (uint32_t b = 0; b < nb; b++) e2EmitImgLoadCall(e, batch[b], dim, tx_expr, vr_expr, kc_expr, uf, 1);
    textAdd(e->out, "  } else {\n");
    for (uint32_t b = 0; b < nb; b++) e2EmitImgLoadCall(e, batch[b], dim, tx_expr, vr_expr, kc_expr, uf, 0);
    textAdd(e->out, "  }\n}\n");
    for (uint32_t b = 0; b < nb; b++) e2EmitImgPack(e, batch[b], 0, 1, dk_expr);
  } else {
    float sbias = 0.0f;
    char cs_decl[360] = "";
    int is_cs = e2TryConstSampler(e->fn, key->samp_v, 0, cs_decl, &sbias);
    char vcond[128], scond[128] = "", gcond[256];
    const int once = key->bkind == 2u && e2ViewOnce(e, key->view_v, 4u);
    if (once) snprintf(vcond, sizeof vcond, "_vh%u != 0ul", key->view_v);
    else snprintf(vcond, sizeof vcond, "%s != 0u && %s[%s].read != 0ul", vbuf, vtab, vbuf);
    if (!is_cs) {
      if (ss != UINT32_MAX) {
        if (!e2NbIsNonNull(e, ss)) snprintf(scond, sizeof scond, "(ns_[%u].flags & 4u) != 0u", ss);
      } else {
        snprintf(scond, sizeof scond, "%s != 0u", sbuf);
      }
    }
    e2BuildGuard(gcond, eg, vcond, scond);
    textAdd(e->out, "if (%s) {\n", gcond);
    if (is_cs) textAdd(e->out, "  %s\n", cs_decl);
    else if (ss != UINT32_MAX) textAdd(e->out, "  device const sampler &_sm%d = *(device const sampler *)&ns_[%u].address_or_read_id;\n", tid, ss);
    else textAdd(e->out, "  %s sampler &_sm%d = *(%s sampler *)&%s[%s].sampler;\n", ssp, tid, ssp, stab, sbuf);
    char smbuf[32];
    const char *smref = is_cs ? "_cs" : (snprintf(smbuf, sizeof smbuf, "_sm%d", tid), smbuf);
    textAdd(e->out, "  const uint _vr%d = %s;\n", tid, vbuf);
    if (key->bkind == 2u) {
      if (once) textAdd(e->out, "  thread const texture%s<float> &_tx%d = *(thread const texture%s<float> *)&_vh%u;\n", kDim[dim], tid, kDim[dim], key->view_v);
      else
        textAdd(e->out, "  %s texture%s<float> &_tx%d = *(%s texture%s<float> *)&%s[_vr%d].read;\n",
              qsp, kDim[dim], tid, qsp, kDim[dim], vtab, tid);
      for (uint32_t b = 0; b < nb; b++)
        e2EmitImgSampleBody(e, batch[b], dim, key->samp_v, is_cs, sbias, smref, tx_expr);
      textAdd(e->out, "}\n");
      for (uint32_t b = 0; b < nb; b++) e2EmitImgPack(e, batch[b], 0, 0, "0u");
    } else {
      textAdd(e->out, "  const uint _kc%d = v2_vcls(%s[_vr%d].word1);\n", tid, vtab, tid);
      if (need_dk) textAdd(e->out, "  _bdk%d = _kc%d;\n", tid, tid);
      textAdd(e->out, "  if (__builtin_expect(_kc%d == 0u, 1)) {\n", tid);
      textAdd(e->out, "    %s texture%s<float> &_tx%d = *(%s texture%s<float> *)&%s[_vr%d].read;\n",
              qsp, kDim[dim], tid, qsp, kDim[dim], vtab, tid);
      for (uint32_t b = 0; b < nb; b++) e2EmitImgGatherCall(e, batch[b], dim, smref, tx_expr, vr_expr, kc_expr, uf, 1);
      textAdd(e->out, "  } else {\n");
      for (uint32_t b = 0; b < nb; b++) e2EmitImgGatherCall(e, batch[b], dim, smref, tx_expr, vr_expr, kc_expr, uf, 0);
      textAdd(e->out, "  }\n}\n");
      for (uint32_t b = 0; b < nb; b++) e2EmitImgPack(e, batch[b], 1, 1, dk_expr);
    }
  }
}

// R86-69 (Neon #4 Bug 3A): approximate a returning (glc=1) 64-bit image atomic (default ON; "0" refuses strictly).
// gfx folds XNATIVE_ATOM64_GLC_APPROX=0 into the stage-cache key as "XN_ATOM64_GLC_STRICT".
static int e2Atom64GlcApprox(void) {
  const char *s = getenv("XNATIVE_ATOM64_GLC_APPROX");
  return !(s && s[0] == '0' && s[1] == 0);
}

static void e2EmitImg(Emit2 *e, const V2Inst *in) {
  const C *c = e->c;
  const Op *op = &c->op[in->aux0];
  const Inst *inst = &op->i;
  const char *nm = inst->row->name;
  unsigned dim = instField(inst, 3, 3), dmask = instField(inst, 8, 4);
  unsigned a16 = instField(inst, 62, 1);
  int is_store = !strcmp(nm, "image_store");
  int is_load = !strcmp(nm, "image_load") || !strcmp(nm, "image_load_mip");
  int is_atom = !strncmp(nm, "image_atomic_", 13);
  int is_resinfo = !strcmp(nm, "image_get_resinfo");
  int is_lod = !strcmp(nm, "image_get_lod");
  int is_gather = !strncmp(nm, "image_gather4", 13);
  int is_sample = !strncmp(nm, "image_sample", 12);
  int has_samp = (in->aux1 & 0x100u) != 0u;
  unsigned naddr = in->aux1 & 0xffu;
  unsigned ncoord = (dim == 0u) ? 1u : (dim == 1u || dim == 4u) ? 2u : 3u;
  static const char *const kDim[] = {"1d", "2d", "3d", "cube_array", "1d_array", "2d_array"};
  if (dim >= 6u) { e2Fail(e, "img dim %u", dim); return; }

  V2Val view_v = e->fn->args[in->arg_off];
  V2Val samp_v = has_samp ? e->fn->args[in->arg_off + 1u] : V2_VAL_NONE;
  uint32_t vs = e2NbSlot(e, view_v);
  uint32_t ss = has_samp ? e2NbSlot(e, samp_v) : UINT32_MAX;
  uint32_t addr_base = in->arg_off + (has_samp ? 2u : 1u);
  V2Val exec_v = e->fn->args[in->arg_off + in->nargs - 1u];
  char vbuf[64], sbuf[64], ebuf[64];
  if (vs != UINT32_MAX) snprintf(vbuf, sizeof vbuf, "ns_[%u].generation", vs);
  else e2FmtVal(e, view_v, vbuf);
  if (has_samp) {
    if (ss != UINT32_MAX) snprintf(sbuf, sizeof sbuf, "ns_[%u].generation", ss);
    else e2FmtVal(e, samp_v, sbuf);
  }
  e2FmtVal(e, exec_v, ebuf);
  int view_unif = (vs != UINT32_MAX) || (e->fn->insts[e->fn->def_inst[view_v]].uni >= V2_UNI_SIMD32);
  int samp_unif = has_samp && ((ss != UINT32_MAX) || (e->fn->insts[e->fn->def_inst[samp_v]].uni >= V2_UNI_SIMD32));
  const char *vtab = view_unif ? "VIEWS_U" : "VIEWS";
  const char *stab = samp_unif ? "SAMPLERS_U" : "SAMPLERS";
  const char *qsp = view_unif ? "constant" : "device const";
  const char *ssp = samp_unif ? "constant" : "device const";
  const char *uf = view_unif ? "_u" : "";
  int tid = ++e->temp_id;

  char abuf[16][64];
  for (unsigned k = 0; k < naddr && k < 16u; k++) e2FmtVal(e, e->fn->args[addr_base + k], abuf[k]);

  int exec_known = (e->lane_pred != BDD_TRUE && exec_v < e->fn->nval && e->fn->val_bdd[exec_v] != BDD_NONE &&
                    bddImplies(&e->fn->bdd, e->lane_pred, e->fn->val_bdd[exec_v]));
  const char *eg = exec_known ? "" : ebuf;
  const char *eand = exec_known ? "" : " && ";

  if (is_store) {
    char dbuf[4][64];
    unsigned di = 0u;
    for (unsigned s = 0; s < 4u; s++) {
      if (((dmask >> s) & 1u) && addr_base + naddr + di < in->arg_off + in->nargs - 1u)
        e2FmtVal(e, e->fn->args[addr_base + naddr + di++], dbuf[s]);
      else snprintf(dbuf[s], 64, "0u");
    }
    char cx[96], cy[96] = "", cz[96] = "";
    e2ImgCo(cx, abuf, 0u, 0u, a16, 0);
    if (ncoord > 1u) e2ImgCo(cy, abuf, 0u, 1u, a16, 0);
    if (ncoord > 2u) e2ImgCo(cz, abuf, 0u, 2u, a16, 0);
    if (vs != UINT32_MAX) {
      if (e2NbIsNull(e, vs)) return;
      char wcond[96], gcond[256];
      snprintf(wcond, sizeof wcond, "ns_[%u].write_or_compare_id != 0ul", vs);
      e2BuildGuard(gcond, eg, wcond, NULL);
      if (gcond[0]) textAdd(e->out, "if (%s) {\n", gcond);
      else textAdd(e->out, "{\n");
      textAdd(e->out, "  v2_mark_uav(ns_[%u].generation, env, true);\n", vs);
      textAdd(e->out, "  uint4 _wd%d = uint4(%s, %s, %s, %s);\n", tid, dbuf[0], dbuf[1], dbuf[2], dbuf[3]);
      int kcls = e2NbKnownVcls(e, vs);
      if (kcls >= 0 && (dim == 0u || dim == 1u || dim == 2u || dim == 5u)) {
        const char *cty = (kcls == 0) ? "float" : (kcls == 1) ? "uint" : "int";
        const char *val_e = (kcls == 0) ? "as_type<float4>(_wd%d)" : (kcls == 1) ? "_wd%d" : "as_type<int4>(_wd%d)";
        char dv[48]; snprintf(dv, sizeof dv, val_e, tid);
        if (dim == 0u)
          textAdd(e->out, "  (*(device const texture1d<%s, access::write> *)&ns_[%u].write_or_compare_id).write(%s, %s);\n", cty, vs, dv, cx);
        else if (dim == 1u)
          textAdd(e->out, "  (*(device const texture2d<%s, access::write> *)&ns_[%u].write_or_compare_id).write(%s, uint2(%s, %s));\n", cty, vs, dv, cx, cy);
        else if (dim == 2u)
          textAdd(e->out, "  (*(device const texture3d<%s, access::write> *)&ns_[%u].write_or_compare_id).write(%s, uint3(%s, %s, %s));\n", cty, vs, dv, cx, cy, cz);
        else
          textAdd(e->out, "  { texture2d_array<%s, access::write> _wt%d = *(device const texture2d_array<%s, access::write> *)&ns_[%u].write_or_compare_id; if (__builtin_expect(%s < _wt%d.get_array_size(), 1)) _wt%d.write(%s, uint2(%s, %s), %s); }\n",
                  cty, tid, cty, vs, cz, tid, tid, dv, cx, cy, cz);
      } else {
        textAdd(e->out, "  const uint _vr%d = ns_[%u].generation, _kc%d = (ns_[%u].flags >> 12) & 3u;\n", tid, vs, tid, vs);
        if (dim == 1u) {
          textAdd(e->out, "  if (__builtin_expect(_kc%d == 0u, 1)) (*(device const texture2d<float, access::write> *)&ns_[%u].write_or_compare_id).write(as_type<float4>(_wd%d), uint2(%s, %s));\n", tid, vs, tid, cx, cy);
          textAdd(e->out, "  else v2_st2_u(_vr%d, _kc%d, _wd%d, uint2(%s, %s), env);\n", tid, tid, tid, cx, cy);
        } else if (dim == 0u) textAdd(e->out, "  v2_st1_u(_vr%d, _kc%d, _wd%d, %s, env);\n", tid, tid, tid, cx);
        else if (dim == 2u) textAdd(e->out, "  v2_st3_u(_vr%d, _kc%d, _wd%d, uint3(%s, %s, %s), env);\n", tid, tid, tid, cx, cy, cz);
        else if (dim == 3u) textAdd(e->out, "  g_storec_u(_vr%d, _kc%d, _wd%d, uint2(%s, %s), %s, env);\n", tid, tid, tid, cx, cy, cz);
        else if (dim == 4u) textAdd(e->out, "  g_store1a_u(_vr%d, _kc%d, _wd%d, %s, %s, env);\n", tid, tid, tid, cx, cy);
        else textAdd(e->out, "  v2_st2a_u(_vr%d, _kc%d, _wd%d, uint2(%s, %s), %s, env);\n", tid, tid, tid, cx, cy, cz);
      }
      textAdd(e->out, "}\n");
      return;
    }
    textAdd(e->out, "if (%s%s%s != 0u && %s[%s].write != 0ul) {\n", eg, eand, vbuf, vtab, vbuf);
    textAdd(e->out, "  const uint _vr%d = %s, _kc%d = v2_vcls(%s[_vr%d].word1);\n", tid, vbuf, tid, vtab, tid);
    textAdd(e->out, "  v2_mark_uav(_vr%d, env, %s);\n", tid, view_unif ? "true" : "false");
    textAdd(e->out, "  uint4 _wd%d = uint4(%s, %s, %s, %s);\n", tid, dbuf[0], dbuf[1], dbuf[2], dbuf[3]);
    if (dim == 0u) textAdd(e->out, "  v2_st1%s(_vr%d, _kc%d, _wd%d, %s, env);\n", uf, tid, tid, tid, cx);
    else if (dim == 1u) textAdd(e->out, "  v2_st2%s(_vr%d, _kc%d, _wd%d, uint2(%s, %s), env);\n", uf, tid, tid, tid, cx, cy);
    else if (dim == 2u) textAdd(e->out, "  v2_st3%s(_vr%d, _kc%d, _wd%d, uint3(%s, %s, %s), env);\n", uf, tid, tid, tid, cx, cy, cz);
    else if (dim == 3u) textAdd(e->out, "  g_storec%s(_vr%d, _kc%d, _wd%d, uint2(%s, %s), %s, env);\n", uf, tid, tid, tid, cx, cy, cz);
    else if (dim == 4u) textAdd(e->out, "  g_store1a%s(_vr%d, _kc%d, _wd%d, %s, %s, env);\n", uf, tid, tid, tid, cx, cy);
    else textAdd(e->out, "  v2_st2a%s(_vr%d, _kc%d, _wd%d, uint2(%s, %s), %s, env);\n", uf, tid, tid, tid, cx, cy, cz);
    textAdd(e->out, "}\n");
    return;
  }

  if (is_atom) {
    static const struct { const char *n, *f; int sign; } kA[11] = {
      {"swap", "exchange", 0}, {"add", "fetch_add", 0}, {"sub", "fetch_sub", 0},
      {"smin", "fetch_min", 1}, {"umin", "fetch_min", 0}, {"smax", "fetch_max", 1},
      {"umax", "fetch_max", 0}, {"and", "fetch_and", 0}, {"or", "fetch_or", 0},
      {"xor", "fetch_xor", 0}, {"cmpswap", "", 0}
    };
    int ak = -1;
    for (int k = 0; k < 11; k++) if (!strcmp(kA[k].n, nm + 13)) { ak = k; break; }
    if (ak < 0 || dim == 3u) { e2Fail(e, "img atomic %s", nm); return; }
    // R86-20b-1: 64-bit (DMASK 0x3) atomic. Metal has only void ulong atomic_max/min on
    // texture*<ulong, access::read_write> (RG32Uint + ShaderAtomic, Apple9): no fetch, no other ops.
    int atom64 = V2_IMG_IS_ATOM64(nm, in->aux1);
    int atom64_ret = atom64 && in->type != V2_T_VOID;
    if (atom64) {
      if ((ak != 4 && ak != 6) || dim != 1u) { e2Fail(e, "img atomic64 %s dim %u", nm, dim); return; }
      if (atom64_ret && !e2Atom64GlcApprox()) { e2Fail(e, "img atomic64 return"); return; }
    }
    char cx[96], cy[96] = "", cz[96] = "", d0[64], d1[64] = "0u";
    e2ImgCo(cx, abuf, 0u, 0u, a16, 0);
    if (ncoord > 1u) e2ImgCo(cy, abuf, 0u, 1u, a16, 0);
    if (ncoord > 2u) e2ImgCo(cz, abuf, 0u, 2u, a16, 0);
    e2FmtVal(e, e->fn->args[addr_base + naddr], d0);
    if (ak == 10 || atom64) e2FmtVal(e, e->fn->args[addr_base + naddr + 1u], d1);
    const char *ty = atom64 ? "ulong" : kA[ak].sign ? "int" : "uint";
    char pstr[256], incond[256];
    if (dim == 0u) { snprintf(pstr, sizeof pstr, "%s", cx); snprintf(incond, sizeof incond, "%s < t.get_width()", cx); }
    else if (dim == 1u) { snprintf(pstr, sizeof pstr, "uint2(%s, %s)", cx, cy); snprintf(incond, sizeof incond, "%s < t.get_width() && %s < t.get_height()", cx, cy); }
    else if (dim == 2u) { snprintf(pstr, sizeof pstr, "uint3(%s, %s, %s)", cx, cy, cz); snprintf(incond, sizeof incond, "%s < t.get_width() && %s < t.get_height() && %s < t.get_depth()", cx, cy, cz); }
    else if (dim == 4u) { snprintf(pstr, sizeof pstr, "%s, %s", cx, cy); snprintf(incond, sizeof incond, "%s < t.get_width() && %s < t.get_array_size()", cx, cy); }
    else { snprintf(pstr, sizeof pstr, "uint2(%s, %s), %s", cx, cy, cz); snprintf(incond, sizeof incond, "%s < t.get_width() && %s < t.get_height() && %s < t.get_array_size()", cx, cy, cz); }
    if (vs != UINT32_MAX && e2NbIsNull(e, vs)) {
      if (atom64_ret) textAdd(e->out, "const uint4 _ip%u = uint4(0u);\n", in->dst);
      if (in->type != V2_T_VOID) { e2EmitLhs(e, in); textAdd(e->out, "0u;\n"); }
      return;
    }
    textAdd(e->out, "uint _ia%d = 0u;\n", tid);
    if (atom64_ret) textAdd(e->out, "uint _iah%d = 0u;\n", tid);
    if (vs != UINT32_MAX) {
      char wcond[144], gcond[300];
      if (atom64)
        snprintf(wcond, sizeof wcond, "ns_[%u].write_or_compare_id != 0ul && ((ns_[%u].flags >> 12) & 3u) == 1u", vs, vs);
      else
        snprintf(wcond, sizeof wcond, "ns_[%u].write_or_compare_id != 0ul", vs);
      e2BuildGuard(gcond, eg, wcond, NULL);
      if (gcond[0]) textAdd(e->out, "if (%s) {\n", gcond);
      else textAdd(e->out, "{\n");
      textAdd(e->out, "  const uint _vr%d = ns_[%u].generation;\n", tid, vs);
      textAdd(e->out, "  texture%s<%s, access::read_write> t = *(device const texture%s<%s, access::read_write> *)&ns_[%u].write_or_compare_id;\n",
              kDim[dim], ty, kDim[dim], ty, vs);
    } else {
      if (atom64)
        // R86-26: the row's view class is in word1 (ViewRow has no `kind`; 18eaeeb8's `.kind` did not compile).
        textAdd(e->out, "if (%s%s%s != 0u && %s[%s].write != 0ul && v2_vcls(%s[%s].word1) == 1u) {\n", eg, eand, vbuf, vtab, vbuf, vtab, vbuf);
      else
        textAdd(e->out, "if (%s%s%s != 0u && %s[%s].write != 0ul) {\n", eg, eand, vbuf, vtab, vbuf);
      textAdd(e->out, "  const uint _vr%d = %s;\n", tid, vbuf);
      textAdd(e->out, "  texture%s<%s, access::read_write> t = *(%s texture%s<%s, access::read_write> *)&%s[_vr%d].write;\n",
              kDim[dim], ty, view_unif ? "constant" : "device const", kDim[dim], ty, vtab, tid);
    }
    textAdd(e->out, "  if (%s) { v2_mark_uav(_vr%d, env, %s);\n", incond, tid, view_unif ? "true" : "false");
    if (atom64 && atom64_ret)
      // XNATIVE_ATOM64_GLC_APPROX=1 only: the stored max/min is exact; the returned value is a racy pre-read,
      // i.e. a bound of the true pre-op value (owner option, R86-20b-1 design §5.1(c)).
      textAdd(e->out, "    const ulong _o%d = t.read(%s).x; t.atomic_%s(%s, ulong4((ulong(%s) << 32) | ulong(%s))); _ia%d = uint(_o%d); _iah%d = uint(_o%d >> 32);\n",
              tid, pstr, ak == 6 ? "max" : "min", pstr, d1, d0, tid, tid, tid, tid);
    else if (atom64)
      textAdd(e->out, "    t.atomic_%s(%s, ulong4((ulong(%s) << 32) | ulong(%s)));\n", ak == 6 ? "max" : "min", pstr, d1, d0);
    else if (ak == 10)
      textAdd(e->out, "    uint4 _ao = uint4(%s, 0u, 0u, 0u); while (!t.atomic_compare_exchange_weak(%s, &_ao, uint4(%s, 0u, 0u, 0u)) && _ao.x == %s) {} _ia%d = _ao.x;\n", d1, pstr, d0, d1, tid);
    else
      textAdd(e->out, "    _ia%d = uint(t.atomic_%s(%s, %s4(%s, 0u, 0u, 0u)).x);\n", tid, kA[ak].f, pstr, ty, d0);
    textAdd(e->out, "  }\n}\n");
    if (atom64_ret) textAdd(e->out, "const uint4 _ip%u = uint4(_ia%d, _iah%d, 0u, 0u);\n", in->dst, tid, tid);
    if (in->type != V2_T_VOID) { e2EmitLhs(e, in); textAdd(e->out, "_ia%d;\n", tid); }
    return;
  }

  int load_cls_d16 = 0; // 1 = use g_image16_cls (for load/gather/resinfo), 0 = half(float) (for sample/lod)
  int need_dk_var = instField(inst, 63, 1) && (is_load || is_gather || is_resinfo);
  char dk_expr[80] = "0u";
  if (need_dk_var) {
    textAdd(e->out, "uint _dkv%d = 0u;\n", tid);
    snprintf(dk_expr, sizeof dk_expr, "_dkv%d", tid);
  }
  textAdd(e->out, "uint4 _ir%u = uint4(0u);\n", in->dst);
  if (is_load) {
    load_cls_d16 = 1;
    char vr_expr[32], kc_expr[32], tx_expr[128];
    snprintf(vr_expr, sizeof vr_expr, "_vr%d", tid);
    snprintf(kc_expr, sizeof kc_expr, "_kc%d", tid);
    if (vs != UINT32_MAX) {
      int has_fb = (instField(inst, 21, 1) || instField(inst, 22, 1)) ? 1 : 0;
      if (e2NbIsNull(e, vs) && !has_fb) {
        snprintf(dk_expr, sizeof dk_expr, "0u");
      } else {
        char vcond[96] = "", gcond[256];
        if (!e2NbIsNonNull(e, vs)) snprintf(vcond, sizeof vcond, "ns_[%u].address_or_read_id != 0ul", vs);
        e2BuildGuard(gcond, eg, vcond, NULL);
        if (gcond[0]) textAdd(e->out, "if (%s) {\n", gcond);
        else textAdd(e->out, "{\n");
        snprintf(tx_expr, sizeof tx_expr, "(*(device const texture%s<float> *)&ns_[%u].address_or_read_id)", kDim[dim], vs);
        int kcls = e2NbKnownVcls(e, vs);
        if (kcls == 0) {
          if (need_dk_var) snprintf(dk_expr, sizeof dk_expr, "0u");
          e2EmitImgLoadCall(e, in, dim, tx_expr, vr_expr, kc_expr, "_u", 1);
        } else {
          if (kcls == 1 || kcls == 2)
            textAdd(e->out, "  const uint _vr%d = ns_[%u].generation, _kc%d = %uu;\n", tid, vs, tid, (unsigned)kcls);
          else
            textAdd(e->out, "  const uint _vr%d = ns_[%u].generation, _kc%d = (ns_[%u].flags >> 12) & 3u;\n", tid, vs, tid, vs);
          if (need_dk_var) textAdd(e->out, "  _dkv%d = _kc%d;\n", tid, tid);
          if (kcls == 1 || kcls == 2) {
            e2EmitImgLoadCall(e, in, dim, tx_expr, vr_expr, kc_expr, "_u", 0);
          } else {
            textAdd(e->out, "  if (__builtin_expect(_kc%d == 0u, 1)) {\n", tid);
            e2EmitImgLoadCall(e, in, dim, tx_expr, vr_expr, kc_expr, "_u", 1);
            textAdd(e->out, "  } else {\n");
            e2EmitImgLoadCall(e, in, dim, tx_expr, vr_expr, kc_expr, "_u", 0);
            textAdd(e->out, "  }\n");
          }
        }
        textAdd(e->out, "}\n");
      }
    } else {
      snprintf(tx_expr, sizeof tx_expr, "(*(%s texture%s<float> *)&%s[_vr%d].read)", qsp, kDim[dim], vtab, tid);
      textAdd(e->out, "if (%s%s%s != 0u && %s[%s].read != 0ul) {\n", eg, eand, vbuf, vtab, vbuf);
      textAdd(e->out, "  const uint _vr%d = %s, _kc%d = v2_vcls(%s[_vr%d].word1);\n", tid, vbuf, tid, vtab, tid);
      if (need_dk_var) textAdd(e->out, "  _dkv%d = _kc%d;\n", tid, tid);
      textAdd(e->out, "  if (__builtin_expect(_kc%d == 0u, 1)) {\n", tid);
      e2EmitImgLoadCall(e, in, dim, tx_expr, vr_expr, kc_expr, uf, 1);
      textAdd(e->out, "  } else {\n");
      e2EmitImgLoadCall(e, in, dim, tx_expr, vr_expr, kc_expr, uf, 0);
      textAdd(e->out, "  }\n}\n");
    }
  } else if (is_resinfo) {
    load_cls_d16 = 1;
    if (vs != UINT32_MAX && e2NbIsNull(e, vs)) {
      snprintf(dk_expr, sizeof dk_expr, "0u");
    } else {
      const char *am = view_unif ? "ANYOF_U" : "ANYOF";
      if (vs != UINT32_MAX) {
        char vcond[96] = "", gcond[256];
        if (!e2NbIsNonNull(e, vs)) snprintf(vcond, sizeof vcond, "ns_[%u].address_or_read_id != 0ul", vs);
        e2BuildGuard(gcond, eg, vcond, NULL);
        if (gcond[0]) textAdd(e->out, "if (%s) {\n", gcond);
        else textAdd(e->out, "{\n");
        textAdd(e->out, "  const uint _vr%d = ns_[%u].generation;\n", tid, vs);
        if (need_dk_var) {
          int kcls = e2NbKnownVcls(e, vs);
          if (kcls >= 0) textAdd(e->out, "  _dkv%d = %uu;\n", tid, (unsigned)kcls);
          else textAdd(e->out, "  _dkv%d = (ns_[%u].flags >> 12) & 3u;\n", tid, vs);
        }
      } else {
        textAdd(e->out, "if (%s%s%s != 0u && %s[%s].read != 0ul) {\n", eg, eand, vbuf, vtab, vbuf);
        textAdd(e->out, "  const uint _vr%d = %s;\n", tid, vbuf);
        if (need_dk_var) textAdd(e->out, "  _dkv%d = v2_vcls(%s[_vr%d].word1);\n", tid, vtab, tid);
      }
      if (dim == 0u) textAdd(e->out, "  uint _rl = %s; _ir%u = uint4(_rl == 0u ? %s(texture1d<uint>, _vr%d).get_width() : 0u, 1u, 1u, 1u);\n", abuf[0], in->dst, am, tid);
      else if (dim == 4u) textAdd(e->out, "  texture1d_array<uint> _rt = %s(texture1d_array<uint>, _vr%d); uint _rl = %s; if (_rl == 0u) _ir%u.xyz = uint3(_rt.get_width(), _rt.get_array_size(), 1u); _ir%u.w = 1u;\n", am, tid, abuf[0], in->dst, in->dst);
      else if (dmask == 8u) textAdd(e->out, "  _ir%u.w = %s(texture%s<uint>, _vr%d).get_num_mip_levels();\n", in->dst, am, kDim[dim], tid);
      else {
        const char *rx = (dmask & 1u) ? "_rt.get_width(_rl)" : "0u";
        const char *ry = (dmask & 2u) ? "_rt.get_height(_rl)" : "0u";
        const char *rz = !(dmask & 4u) ? "0u" : dim == 2u ? "_rt.get_depth(_rl)" : dim == 5u ? "_rt.get_array_size()" : dim == 3u ? "_rt.get_array_size() * 6u" : "1u";
        textAdd(e->out, "  texture%s<uint> _rt = %s(texture%s<uint>, _vr%d); uint _rl = %s, _rn = _rt.get_num_mip_levels(); if (_rl < _rn) _ir%u.xyz = uint3(%s, %s, %s); _ir%u.w = _rn;\n",
                kDim[dim], am, kDim[dim], tid, abuf[0], in->dst, rx, ry, rz, in->dst);
      }
      textAdd(e->out, "}\n");
    }
  } else if (is_lod) {
    char cx[96], cy[96];
    e2ImgCo(cx, abuf, 0u, 0u, a16, 1);
    e2ImgCo(cy, abuf, 0u, 1u, a16, 1);
    char cs_decl[360] = "";
    int is_cs = e2TryConstSampler(e->fn, samp_v, 0, cs_decl, NULL);
    char vcond[128] = "", scond[128] = "", gcond[256];
    if (vs != UINT32_MAX) { if (!e2NbIsNonNull(e, vs)) snprintf(vcond, sizeof vcond, "ns_[%u].address_or_read_id != 0ul", vs); }
    else snprintf(vcond, sizeof vcond, "%s != 0u && %s[%s].read != 0ul", vbuf, vtab, vbuf);
    if (!is_cs) {
      if (ss != UINT32_MAX) { if (!e2NbIsNonNull(e, ss)) snprintf(scond, sizeof scond, "(ns_[%u].flags & 4u) != 0u", ss); }
      else snprintf(scond, sizeof scond, "%s != 0u", sbuf);
    }
    e2BuildGuard(gcond, vcond, scond, NULL);
    if (gcond[0]) textAdd(e->out, "if (%s) {\n", gcond);
    else textAdd(e->out, "{\n");
    if (is_cs) textAdd(e->out, "  %s\n", cs_decl);
    else if (ss != UINT32_MAX) textAdd(e->out, "  device const sampler &_sm%d = *(device const sampler *)&ns_[%u].address_or_read_id;\n", tid, ss);
    else textAdd(e->out, "  %s sampler &_sm%d = *(%s sampler *)&%s[%s].sampler;\n", ssp, tid, ssp, stab, sbuf);
    char smbuf[32];
    const char *smref = is_cs ? "_cs" : (snprintf(smbuf, sizeof smbuf, "_sm%d", tid), smbuf);
    // 2D (dim 1) or 2D array (dim 5; image.c refuses the rest): both the native-bind and the table branch take the
    // view as the array type for dim 5. The LOD uses the spatial (x, y) coordinates only.
    const char *lt = (dim == 5u) ? "texture2d_array<float>" : "texture2d<float>";
    if (vs != UINT32_MAX) {
      textAdd(e->out, "  device const %s &_lt = *(device const %s *)&ns_[%u].address_or_read_id; float2 _lp = float2(%s, %s); float4 _lr = 0.0f;\n", lt, lt, vs, cx, cy);
    } else {
      textAdd(e->out, "  const uint _vr%d = %s;\n", tid, vbuf);
      textAdd(e->out, "  %s %s &_lt = *(%s %s *)&%s[_vr%d].read; float2 _lp = float2(%s, %s); float4 _lr = 0.0f;\n", qsp, lt, qsp, lt, vtab, tid, cx, cy);
    }
    if (dmask & 1u) textAdd(e->out, "  _lr.x = _lt.calculate_clamped_lod(%s, _lp);\n", smref);
    if (dmask & 2u) textAdd(e->out, "  _lr.y = _lt.calculate_unclamped_lod(%s, _lp);\n", smref);
    textAdd(e->out, "  _ir%u = as_type<uint4>(_lr);\n}\n", in->dst);
  } else if (is_gather || is_sample) {
    int mo = 0, mb = 0, mc = 0, md = 0, ml = 0, mlz = 0, mcl = 0;
    for (const char *p = nm + (is_gather ? 13 : 12); *p;) {
      if (!strncmp(p, "_lz", 3)) { mlz = 1; p += 3; }
      else if (!strncmp(p, "_cl", 3)) { mcl = 1; p += 3; }
      else if (!strncmp(p, "_c", 2)) { mc = 1; p += 2; }
      else if (!strncmp(p, "_b", 2)) { mb = 1; p += 2; }
      else if (!strncmp(p, "_d", 2)) { md = 1; p += 2; }
      else if (!strncmp(p, "_l", 2)) { ml = 1; p += 2; }
      else if (!strncmp(p, "_o", 2)) { mo = 1; p += 2; }
      else break;
    }
    unsigned at = 0u;
    unsigned o_idx = at; if (mo) at++;
    unsigned b_idx = at; if (mb) at++;
    unsigned c_idx = at; if (mc) at++;
    unsigned d_idx = at;
    if (md) at += (dim == 0u || dim == 4u) ? 2u : (dim == 2u) ? 6u : 4u;
    char cx[96], cy[96] = "", cz[96] = "", clod[96] = "";
    e2ImgCo(cx, abuf, at, 0u, a16, 1);
    if (ncoord > 1u) e2ImgCo(cy, abuf, at, 1u, a16, 1);
    if (ncoord > 2u) e2ImgCo(cz, abuf, at, 2u, a16, 1);
    if (ml || mcl) e2ImgCo(clod, abuf, at, ncoord, a16, 1);

    float sbias = 0.0f;
    char cs_decl[360] = "";
    int is_cs = e2TryConstSampler(e->fn, samp_v, mc, cs_decl, &sbias);
    if (is_gather) {
      load_cls_d16 = 1;
      unsigned ch = (dmask & 1u) ? 0u : (dmask & 2u) ? 1u : (dmask & 4u) ? 2u : 3u;
      static const char *const kCompCh[] = {"x", "y", "z", "w"};
      int has_fb = (instField(inst, 21, 1) || instField(inst, 22, 1)) ? 1 : 0;
      if (vs != UINT32_MAX && e2NbIsNull(e, vs) && !has_fb) {
        snprintf(dk_expr, sizeof dk_expr, "0u");
      } else {
        char vcond[128] = "", scond[128] = "", gcond[256];
        if (vs != UINT32_MAX) { if (!e2NbIsNonNull(e, vs)) snprintf(vcond, sizeof vcond, "ns_[%u].address_or_read_id != 0ul", vs); }
        else snprintf(vcond, sizeof vcond, "%s != 0u && %s[%s].read != 0ul", vbuf, vtab, vbuf);
        if (!is_cs) {
          if (ss != UINT32_MAX) { if (!e2NbIsNonNull(e, ss)) snprintf(scond, sizeof scond, "(ns_[%u].flags & 4u) != 0u", ss); }
          else snprintf(scond, sizeof scond, "%s != 0u", sbuf);
        }
        e2BuildGuard(gcond, eg, vcond, scond);
        if (gcond[0]) textAdd(e->out, "if (%s) {\n", gcond);
        else textAdd(e->out, "{\n");
        if (is_cs) textAdd(e->out, "  %s\n", cs_decl);
        else if (ss != UINT32_MAX) textAdd(e->out, "  device const sampler &_sm%d = *(device const sampler *)&ns_[%u].address_or_read_id;\n", tid, ss);
        else textAdd(e->out, "  %s sampler &_sm%d = *(%s sampler *)&%s[%s].sampler;\n", ssp, tid, ssp, stab, sbuf);
        char smbuf[32];
        const char *smref = is_cs ? "_cs" : (snprintf(smbuf, sizeof smbuf, "_sm%d", tid), smbuf);
        int kcls = (vs != UINT32_MAX) ? e2NbKnownVcls(e, vs) : -1;
        if (ml && dim == 1u) {
          if (need_dk_var) {
            if (vs != UINT32_MAX) {
              if (kcls >= 0) textAdd(e->out, "  _dkv%d = %uu;\n", tid, (unsigned)kcls);
              else textAdd(e->out, "  _dkv%d = (ns_[%u].flags >> 12) & 3u;\n", tid, vs);
            } else {
              textAdd(e->out, "  const uint _vr%d = %s;\n  _dkv%d = v2_vcls(%s[_vr%d].word1);\n", tid, vbuf, tid, vtab, tid);
            }
          }
          char offarg[96] = "int2(0)";
          if (mo) {
            textAdd(e->out, "  int2 _go%d = int2(int(%s << 26) >> 26, int(%s << 18) >> 26);\n", tid, abuf[o_idx], abuf[o_idx]);
            snprintf(offarg, sizeof offarg, "_go%d", tid);
          }
          if (vs != UINT32_MAX) textAdd(e->out, "  device const texture2d<float> &_gt = *(device const texture2d<float> *)&ns_[%u].address_or_read_id;\n", vs);
          else {
            if (!need_dk_var) textAdd(e->out, "  const uint _vr%d = %s;\n", tid, vbuf);
            textAdd(e->out, "  %s texture2d<float> &_gt = *(%s texture2d<float> *)&%s[_vr%d].read;\n", qsp, qsp, vtab, tid);
          }
          textAdd(e->out, "  uint _gl = uint(clamp(rint(%s), 0.0f, float(_gt.get_num_mip_levels() - 1u)));\n", clod);
          textAdd(e->out, "  _ir%u = as_type<uint4>(g_gather(_gt, %s, float2(%s, %s), _gl, %s, %uu));\n", in->dst, smref, cx, cy, offarg, ch);
        } else if (dim == 1u || dim == 5u) {
          char vr_expr[32], kc_expr[32], tx_expr[128];
          snprintf(vr_expr, sizeof vr_expr, "_vr%d", tid);
          snprintf(kc_expr, sizeof kc_expr, "_kc%d", tid);
          if (vs != UINT32_MAX) snprintf(tx_expr, sizeof tx_expr, "(*(device const texture%s<float> *)&ns_[%u].address_or_read_id)", kDim[dim], vs);
          else snprintf(tx_expr, sizeof tx_expr, "(*(%s texture%s<float> *)&%s[_vr%d].read)", qsp, kDim[dim], vtab, tid);
          if (vs != UINT32_MAX && kcls == 0) {
            if (need_dk_var) snprintf(dk_expr, sizeof dk_expr, "0u");
            e2EmitImgGatherCall(e, in, dim, smref, tx_expr, vr_expr, kc_expr, "_u", 1);
          } else {
            if (vs != UINT32_MAX) {
              if (kcls == 1 || kcls == 2)
                textAdd(e->out, "  const uint _vr%d = ns_[%u].generation, _kc%d = %uu;\n", tid, vs, tid, (unsigned)kcls);
              else
                textAdd(e->out, "  const uint _vr%d = ns_[%u].generation, _kc%d = (ns_[%u].flags >> 12) & 3u;\n", tid, vs, tid, vs);
            } else {
              textAdd(e->out, "  const uint _vr%d = %s, _kc%d = v2_vcls(%s[_vr%d].word1);\n", tid, vbuf, tid, vtab, tid);
            }
            if (need_dk_var) textAdd(e->out, "  _dkv%d = _kc%d;\n", tid, tid);
            if (kcls == 1 || kcls == 2) {
              e2EmitImgGatherCall(e, in, dim, smref, tx_expr, vr_expr, kc_expr, uf, 0);
            } else {
              textAdd(e->out, "  if (__builtin_expect(_kc%d == 0u, 1)) {\n", tid);
              e2EmitImgGatherCall(e, in, dim, smref, tx_expr, vr_expr, kc_expr, uf, 1);
              textAdd(e->out, "  } else {\n");
              e2EmitImgGatherCall(e, in, dim, smref, tx_expr, vr_expr, kc_expr, uf, 0);
              textAdd(e->out, "  }\n");
            }
          }
        } else if (dim == 3u) {
          if (vs != UINT32_MAX) {
            if (need_dk_var) textAdd(e->out, "  _dkv%d = (ns_[%u].flags >> 12) & 3u;\n", tid, vs);
            textAdd(e->out, "  Cube _cq%d = g_cube(%s, %s, %s);\n", tid, cx, cy, cz);
            textAdd(e->out, "  _ir%u = as_type<uint4>((*(device const texturecube_array<float> *)&ns_[%u].address_or_read_id).gather(%s, _cq%d.dir, _cq%d.layer, component::%s));\n",
                    in->dst, vs, smref, tid, tid, kCompCh[ch]);
          } else {
            textAdd(e->out, "  const uint _vr%d = %s;\n", tid, vbuf);
            if (need_dk_var) textAdd(e->out, "  _dkv%d = v2_vcls(%s[_vr%d].word1);\n", tid, vtab, tid);
            textAdd(e->out, "  Cube _cq%d = g_cube(%s, %s, %s);\n", tid, cx, cy, cz);
            textAdd(e->out, "  _ir%u = as_type<uint4>((*(%s texturecube_array<float> *)&%s[_vr%d].read).gather(%s, _cq%d.dir, _cq%d.layer, component::%s));\n",
                    in->dst, qsp, vtab, tid, smref, tid, tid, kCompCh[ch]);
          }
        } else { e2Fail(e, "gather dim %u", dim); }
        textAdd(e->out, "}\n");
      }
    } else {
      int implicit = !ml && !mlz && !md;
      int compute_quad = implicit && (c->p->stage == GPU_COMPUTE);
      int pixel_grad = implicit && c->p->stage == GPU_PIXEL && dim != 0 && dim != 4 &&
                       (!view_unif || (!is_cs && !samp_unif));
      int run_all_lanes = implicit || exec_known;
      int has_fb = (instField(inst, 21, 1) || instField(inst, 22, 1)) ? 1 : 0;
      if (vs != UINT32_MAX && e2NbIsNull(e, vs) && !implicit && !has_fb) {
        // Null-folded non-derivative read-only image_sample -> _ir stays uint4(0u)!
      } else {
      if (pixel_grad) {
        const char *ty = dim == 2 || dim == 3 ? "float3" : "float2";
        if (dim == 3) textAdd(e->out, "Cube _cq%d = g_cube(%s, %s, %s); float3 _qh%d = _cq%d.dir;\n", tid,cx,cy,cz,tid,tid);
        else if (dim == 2) textAdd(e->out, "float3 _qh%d = float3(%s, %s, %s);\n", tid,cx,cy,cz);
        else textAdd(e->out, "float2 _qh%d = float2(%s, %s);\n", tid,cx,cy);
        textAdd(e->out, "%s _qu%d = dfdx(_qh%d), _qw%d = dfdy(_qh%d);\n", ty,tid,tid,tid,tid);
      }
      if (compute_quad) {
        if (dim == 3u) { e2Fail(e, "compute quad cube"); return; }
        unsigned ng = (dim == 0u || dim == 4u) ? 1u : (dim == 2u) ? 3u : 2u;
        const char *gty = (ng == 1u) ? "float" : (ng == 2u) ? "float2" : "float3";
        if (ng == 1u) textAdd(e->out, "%s _qh%d = %s;\n", gty, tid, cx);
        else if (ng == 2u) textAdd(e->out, "%s _qh%d = float2(%s, %s);\n", gty, tid, cx, cy);
        else textAdd(e->out, "%s _qh%d = float3(%s, %s, %s);\n", gty, tid, cx, cy, cz);
        textAdd(e->out, "%s _qc%d = LANES(_qh%d, ushort(LANE & 28u)), _qu%d = LANES(_qh%d, ushort((LANE & 28u) + 1u)) - _qc%d, _qw%d = LANES(_qh%d, ushort((LANE & 28u) + 2u)) - _qc%d;\n",
                gty, tid, tid, tid, tid, tid, tid, tid, tid);
      }
      char vcond[128] = "", scond[128] = "", gcond[256];
      const int once = !mc && !compute_quad && !pixel_grad && e2ViewOnce(e, view_v, 4u);
      if (vs != UINT32_MAX) { if (!e2NbIsNonNull(e, vs)) snprintf(vcond, sizeof vcond, "ns_[%u].address_or_read_id != 0ul", vs); }
      else if (once) snprintf(vcond, sizeof vcond, "_vh%u != 0ul", view_v);
      else snprintf(vcond, sizeof vcond, "%s != 0u && %s[%s].read != 0ul", vbuf, vtab, vbuf);
      if (!is_cs) {
        if (ss != UINT32_MAX) { if (!e2NbIsNonNull(e, ss)) snprintf(scond, sizeof scond, "(ns_[%u].flags & %uu) != 0u", ss, mc ? 64u : 4u); }
        else snprintf(scond, sizeof scond, "%s != 0u", sbuf);
      }
      e2BuildGuard(gcond, run_all_lanes ? NULL : ebuf, vcond, scond);
      if (gcond[0]) textAdd(e->out, "if (%s) {\n", gcond);
      else textAdd(e->out, "{\n");
      if (is_cs) textAdd(e->out, "  %s\n", cs_decl);
      else if (ss != UINT32_MAX) textAdd(e->out, "  device const sampler &_sm%d = *(device const sampler *)&ns_[%u].%s;\n", tid, ss, mc ? "write_or_compare_id" : "address_or_read_id");
      else textAdd(e->out, "  %s sampler &_sm%d = *(%s sampler *)&%s[%s].%s;\n", ssp, tid, ssp, stab, sbuf, mc ? "compare" : "sampler");
      char smbuf[32];
      const char *smref = is_cs ? "_cs" : (snprintf(smbuf, sizeof smbuf, "_sm%d", tid), smbuf);
      if (vs == UINT32_MAX && !once) textAdd(e->out, "  const uint _vr%d = %s;\n", tid, vbuf);
      if (!mc && !compute_quad && !pixel_grad) {
        char tx_expr[128];
        if (vs != UINT32_MAX) snprintf(tx_expr, sizeof tx_expr, "(*(device const texture%s<float> *)&ns_[%u].address_or_read_id)", kDim[dim], vs);
        else if (once) snprintf(tx_expr, sizeof tx_expr, "(*(thread const texture%s<float> *)&_vh%u)", kDim[dim], view_v);
        else snprintf(tx_expr, sizeof tx_expr, "(*(%s texture%s<float> *)&%s[_vr%d].read)", qsp, kDim[dim], vtab, tid);
        e2EmitImgSampleBody(e, in, dim, samp_v, is_cs, sbias, smref, tx_expr);
      } else {
        char offs[64] = "";
        if (mo) {
          textAdd(e->out, "  int2 _so%d = int2(int(%s << 26) >> 26, int(%s << 18) >> 26);\n", tid, abuf[o_idx], abuf[o_idx]);
          snprintf(offs, sizeof offs, ", _so%d", tid);
        }
        char bias_e[192] = "";
        if (mb) {
          if (a16) snprintf(bias_e, sizeof bias_e, "float(as_type<half>(ushort(%s)))", abuf[b_idx]);
          else snprintf(bias_e, sizeof bias_e, "as_type<float>(%s)", abuf[b_idx]);
        }
        if (sbias != 0.0f) {
          char tmpb[224];
          if (bias_e[0]) snprintf(tmpb, sizeof tmpb, "((%s) + %.6ff)", bias_e, sbias);
          else snprintf(tmpb, sizeof tmpb, "%.6ff", sbias);
          snprintf(bias_e, sizeof bias_e, "%s", tmpb);
        }
        if (!is_cs && !mc && !mlz && !ml && ss == UINT32_MAX) {
          const V2Inst *si = &e->fn->insts[e->fn->def_inst[samp_v]];
          if (si->kind == V2_OP_RESOLVE_SAMP && si->nargs >= 4u) {
            V2Val w2v = e->fn->args[si->arg_off + 2u];
            uint32_t w2c = 0;
            int w2_zero = (w2v < e->fn->nval && e->fn->insts[e->fn->def_inst[w2v]].kind == V2_OP_CONST &&
                           ((w2c = (uint32_t)e->fn->insts[e->fn->def_inst[w2v]].imm64), (w2c & 0x3fffu) == 0u));
            if (!w2_zero) {
              char w2b[64], tmpb[240];
              e2FmtVal(e, w2v, w2b);
              if (bias_e[0]) snprintf(tmpb, sizeof tmpb, "((%s) + g_raw_bias(%s))", bias_e, w2b);
              else snprintf(tmpb, sizeof tmpb, "g_raw_bias(%s)", w2b);
              snprintf(bias_e, sizeof bias_e, "%s", tmpb);
            }
          }
        }
        if (dim == 3u && !pixel_grad) textAdd(e->out, "  Cube _cq%d = g_cube(%s, %s, %s);\n", tid, cx, cy, cz);
        char lod_arg[384] = "";
        if (dim != 0u && dim != 4u) {
          if (mlz) snprintf(lod_arg, sizeof lod_arg, mc ? ", level(0u)" : ", level(0.0f)");
          else if (ml) snprintf(lod_arg, sizeof lod_arg, mc ? ", level(uint(%s))" : ", level(%s)", clod);
          else if (md || compute_quad || pixel_grad) {
            static const char *const kGrad[6] = {"", "gradient2d", "gradient3d", "gradientcube", "", "gradient2d"};
            char dx[160] = "", dy[160] = "";
            if (compute_quad || pixel_grad) {
              snprintf(dx, sizeof dx, "_qu%d", tid);
              snprintf(dy, sizeof dy, "_qw%d", tid);
            } else if (dim == 1u || dim == 5u) {
              snprintf(dx, sizeof dx, "float2(as_type<float>(%s), as_type<float>(%s))", abuf[d_idx], abuf[d_idx + 1u]);
              snprintf(dy, sizeof dy, "float2(as_type<float>(%s), as_type<float>(%s))", abuf[d_idx + 2u], abuf[d_idx + 3u]);
            } else if (dim == 2u) {
              snprintf(dx, sizeof dx, "float3(as_type<float>(%s), as_type<float>(%s), as_type<float>(%s))", abuf[d_idx], abuf[d_idx + 1u], abuf[d_idx + 2u]);
              snprintf(dy, sizeof dy, "float3(as_type<float>(%s), as_type<float>(%s), as_type<float>(%s))", abuf[d_idx + 3u], abuf[d_idx + 4u], abuf[d_idx + 5u]);
            } else if (dim == 3u) {
              snprintf(dx, sizeof dx, "g_face(_cq%d.face, 2.0f * as_type<float>(%s), 2.0f * as_type<float>(%s), 0.0f)", tid, abuf[d_idx], abuf[d_idx + 1u]);
              snprintf(dy, sizeof dy, "g_face(_cq%d.face, 2.0f * as_type<float>(%s), 2.0f * as_type<float>(%s), 0.0f)", tid, abuf[d_idx + 2u], abuf[d_idx + 3u]);
            }
            if (bias_e[0]) {
              textAdd(e->out, "  float _sb%d = exp2(%s);\n", tid, bias_e);
              char tx[192], ty[192];
              snprintf(tx, sizeof tx, "(%s) * _sb%d", dx, tid);
              snprintf(ty, sizeof ty, "(%s) * _sb%d", dy, tid);
              snprintf(dx, sizeof dx, "%s", tx);
              snprintf(dy, sizeof dy, "%s", ty);
            }
            if (mcl) snprintf(lod_arg, sizeof lod_arg, ", %s(%s, %s), min_lod_clamp(%s)", kGrad[dim], dx, dy, clod);
            else snprintf(lod_arg, sizeof lod_arg, ", %s(%s, %s)", kGrad[dim], dx, dy);
          } else if (bias_e[0]) {
            if (mcl) snprintf(lod_arg, sizeof lod_arg, ", bias(%s), min_lod_clamp(%s)", bias_e, clod);
            else snprintf(lod_arg, sizeof lod_arg, ", bias(%s)", bias_e);
          } else if (mcl) {
            snprintf(lod_arg, sizeof lod_arg, ", min_lod_clamp(%s)", clod);
          }
        }
        char pstr[256];
        if (compute_quad) {
          if (dim == 4u) snprintf(pstr, sizeof pstr, "_qh%d, g_layer(%s)", tid, cy);
          else if (dim == 5u) snprintf(pstr, sizeof pstr, "_qh%d, g_layer(%s)", tid, cz);
          else snprintf(pstr, sizeof pstr, "_qh%d", tid);
        } else {
          if (dim == 0u) snprintf(pstr, sizeof pstr, "%s", cx);
          else if (dim == 1u) snprintf(pstr, sizeof pstr, "float2(%s, %s)", cx, cy);
          else if (dim == 2u) snprintf(pstr, sizeof pstr, "float3(%s, %s, %s)", cx, cy, cz);
          else if (dim == 3u) snprintf(pstr, sizeof pstr, "_cq%d.dir, _cq%d.layer", tid, tid);
          else if (dim == 4u) snprintf(pstr, sizeof pstr, "%s, g_layer(%s)", cx, cy);
          else snprintf(pstr, sizeof pstr, "float2(%s, %s), g_layer(%s)", cx, cy, cz);
        }
        if (mc) {
          if (dim != 1u && dim != 3u && dim != 5u) { e2Fail(e, "sample_c dim %u", dim); return; }
          if (vs != UINT32_MAX) {
            textAdd(e->out, "  float _sc%d = (*(device const depth%s<float> *)&ns_[%u].address_or_read_id).sample_compare(%s, %s, as_type<float>(%s)%s%s);\n",
                    tid, kDim[dim], vs, smref, pstr, abuf[c_idx], lod_arg, offs);
          } else {
            textAdd(e->out, "  float _sc%d = (*(%s depth%s<float> *)&%s[_vr%d].read).sample_compare(%s, %s, as_type<float>(%s)%s%s);\n",
                    tid, qsp, kDim[dim], vtab, tid, smref, pstr, abuf[c_idx], lod_arg, offs);
          }
          textAdd(e->out, "  _ir%u = uint4(as_type<uint>(_sc%d), 0u, 0u, 0u);\n", in->dst, tid);
        } else {
          if (vs != UINT32_MAX) {
            textAdd(e->out, "  _ir%u = as_type<uint4>((*(device const texture%s<float> *)&ns_[%u].address_or_read_id).sample(%s, %s%s%s));\n",
                    in->dst, kDim[dim], vs, smref, pstr, lod_arg, offs);
          } else {
            textAdd(e->out, "  _ir%u = as_type<uint4>((*(%s texture%s<float> *)&%s[_vr%d].read).sample(%s, %s%s%s));\n",
                    in->dst, qsp, kDim[dim], vtab, tid, smref, pstr, lod_arg, offs);
          }
        }
      }
      textAdd(e->out, "}\n");
      }
    }
  } else {
    e2Fail(e, "img op %s", nm);
    return;
  }

  e2EmitImgPack(e, in, is_gather, load_cls_d16, dk_expr);
}

static void e2EmitDppLane(char lbuf[160], char inbuf[96], uint32_t w, int eight) {
  snprintf(inbuf, 96, "true");
  if (eight) {
    snprintf(lbuf, 160, "((LANE & ~7u) | ((0x%xu >> ((LANE & 7u) * 3u)) & 7u))", w >> 8);
    return;
  }
  unsigned k = (w >> 8) & 511u, n = k & 15u;
  if (k < 0x100u) snprintf(lbuf, 160, "((LANE & ~3u) | ((0x%xu >> ((LANE & 3u) * 2u)) & 3u))", k);
  else if (k < 0x110u) { snprintf(lbuf, 160, "(LANE + %uu)", n); snprintf(inbuf, 96, "((LANE & 15u) + %uu < 16u)", n); }
  else if (k < 0x120u) { snprintf(lbuf, 160, "(LANE - %uu)", n); snprintf(inbuf, 96, "((LANE & 15u) >= %uu)", n); }
  else if (k < 0x130u) snprintf(lbuf, 160, "((LANE & ~15u) | ((LANE - %uu) & 15u))", n);
  else if (k == 0x140u) snprintf(lbuf, 160, "(LANE ^ 15u)");
  else if (k == 0x141u) snprintf(lbuf, 160, "(LANE ^ 7u)");
  else if (k >= 0x150u && k < 0x160u) snprintf(lbuf, 160, "((LANE & ~15u) | %uu)", n);
  else snprintf(lbuf, 160, "((LANE & ~15u) | ((LANE & 15u) ^ %uu))", n);
}

static void e2EmitAtomicExpr(Emit2 *e, const char *op, const char *ap, const char *v0, const char *v1) {
  static const struct { const char *name, *fn; int sign; } kAt[13] = {
    {"swap", "atomic_exchange_explicit", 0}, {"add", "atomic_fetch_add_explicit", 0},
    {"sub", "atomic_fetch_sub_explicit", 0}, {"smin", "atomic_fetch_min_explicit", 1},
    {"umin", "atomic_fetch_min_explicit", 0}, {"smax", "atomic_fetch_max_explicit", 1},
    {"umax", "atomic_fetch_max_explicit", 0}, {"and", "atomic_fetch_and_explicit", 0},
    {"or", "atomic_fetch_or_explicit", 0}, {"xor", "atomic_fetch_xor_explicit", 0},
    {"cmpswap", "", 2}, {"fmin", "g_afmin", 3}, {"fmax", "g_afmax", 3}
  };
  int k = -1;
  for (int i = 0; i < 13; i++) if (!strcmp(kAt[i].name, op)) { k = i; break; }
  if (k < 0) { e2Fail(e, "atomic %s", op); textAdd(e->out, "0u"); return; }
  if (kAt[k].sign == 2) textAdd(e->out, "g_cas((device atomic_uint *)(%s), %s, %s)", ap, v0, v1);
  else if (kAt[k].sign == 3) textAdd(e->out, "%s((device atomic_uint *)(%s), %s)", kAt[k].fn, ap, v0);
  else if (kAt[k].sign == 1) textAdd(e->out, "uint(%s((device atomic_int *)(%s), int(%s), memory_order_relaxed))", kAt[k].fn, ap, v0);
  else textAdd(e->out, "%s((device atomic_uint *)(%s), %s, memory_order_relaxed)", kAt[k].fn, ap, v0);
}

static void e2EmitPlace(Text *out, const C *c, int quads, const char *idx, unsigned axis) {
  unsigned g0 = c->p->group[0] ? c->p->group[0] : 1u;
  unsigned g1 = c->p->group[1] ? c->p->group[1] : 1u;
  if (axis == 2u) { textAdd(out, "((%s) / %uu)", idx, g0 * g1); return; }
  if (quads && (g0 % 2u == 0u) && (g1 % 2u == 0u)) {
    if (axis == 0u) textAdd(out, "((((%s) / 4u %% %uu) * 2u) + ((%s) & 1u))", idx, g0 / 2u, idx);
    else textAdd(out, "((((%s) / %uu %% %uu) * 2u) + (((%s) >> 1) & 1u))", idx, g0 * 2u, g1 / 2u, idx);
    return;
  }
  if (axis == 0u) textAdd(out, "((%s) %% %uu)", idx, g0);
  else textAdd(out, "((%s) / %uu %% %uu)", idx, g0, g1);
}

static int e2VsHasMisc(uint32_t v) { return (v & ((1u << 24) | 0x1f0000u)) != 0u; }
static int e2VsClipBase(uint32_t v, unsigned k) {
  if (e2VsHasMisc(v)) { if (k == 1u) return -2; k--; }
  if ((v & (1u << 22)) && k-- == 1u) return 0;
  return (v & (1u << 23)) && k == 1u ? 4 : -1;
}
static unsigned e2VsClipCount(uint32_t v) {
  unsigned n = 0u;
  for (unsigned k = 0; k < 8u; k++) if (((v >> k) & 1u) && (v & (k < 4u ? (1u << 22) : (1u << 23)))) n++;
  return n;
}
static int e2MsClipBase(uint32_t v, unsigned k) {
  if ((v & (1u << 22)) && k-- == 1u) return 0;
  return (v & (1u << 23)) && k == 1u ? 4 : -1;
}
static unsigned e2MsClipCount(uint32_t v) {
  unsigned n = 0u;
  for (unsigned k = 0; k < 8u; k++) n += (v >> k) & 1u;
  return n;
}
static void e2EmitLdsHelpers(Text *out, const gpuProgram *p, int at) {
  textAdd(out, "#define LDS_N %uu\n#define LDS_R(a) g_ldsR(a, lds_)\n#define LDS_W(a, v) g_ldsW(a, v, lds_)\n#define LDS_R2(a) g_ldsR2(a, lds_)\n#define LDS_W2(a, v0, v1) g_ldsW2(a, uint2(v0, v1), lds_)\n#define LDS_SUB(i, m, v) g_ldsSub(i, m, v, lds_)\n",
          (p->lds_bytes + 3u) / 4u);
  textAdd(out, "inline uint g_ldsR(uint a, threadgroup %s *l) { return (a >> 2) < LDS_N ? %s : 0u; }\n",
          at ? "atomic_uint" : "uint", at ? "atomic_load_explicit(&l[a >> 2], memory_order_relaxed)" : "l[a >> 2]");
  textAdd(out, "inline void g_ldsW(uint a, uint v, threadgroup %s *l) { if ((a >> 2) < LDS_N) %s; }\n",
          at ? "atomic_uint" : "uint", at ? "atomic_store_explicit(&l[a >> 2], v, memory_order_relaxed)" : "l[a >> 2] = v");
  textAdd(out, "inline uint2 g_ldsR2(uint a, threadgroup %s *l) { uint i = a >> 2; if (__builtin_expect(i + 1u < LDS_N, 1)) return uint2(%s, %s); return uint2(g_ldsR(a, l), g_ldsR(a + 4u, l)); }\n",
          at ? "atomic_uint" : "uint", at ? "atomic_load_explicit(&l[i], memory_order_relaxed)" : "l[i]", at ? "atomic_load_explicit(&l[i + 1u], memory_order_relaxed)" : "l[i + 1u]");
  textAdd(out, "inline void g_ldsW2(uint a, uint2 v, threadgroup %s *l) { uint i = a >> 2; if (__builtin_expect(i + 1u < LDS_N, 1)) { %s; %s; } else { g_ldsW(a, v.x, l); g_ldsW(a + 4u, v.y, l); } }\n",
          at ? "atomic_uint" : "uint", at ? "atomic_store_explicit(&l[i], v.x, memory_order_relaxed)" : "l[i] = v.x", at ? "atomic_store_explicit(&l[i + 1u], v.y, memory_order_relaxed)" : "l[i + 1u] = v.y");
  if (at) textAdd(out, "inline void g_ldsSub(uint i, uint m, uint v, threadgroup atomic_uint *l) { uint old = atomic_load_explicit(&l[i], memory_order_relaxed); while (!atomic_compare_exchange_weak_explicit(&l[i], &old, (old & ~m) | v, memory_order_relaxed, memory_order_relaxed)) {} }\n");
}

static void e2EmitInst(Emit2 *e, const V2Inst *in) {
  if (in->flags & V2_F_DEAD) return;
  if (e->elide_inst && e->elide_inst[in->id]) return;
  if (in->kind == V2_OP_CONST || in->kind == V2_OP_PARAM || in->kind == V2_OP_PHI ||
      in->kind == V2_OP_JUMP || in->kind == V2_OP_BRANCH || in->kind == V2_OP_END) return;

  char a[16][64];
  for (uint8_t k = 0; k < in->nargs && k < 16u; k++) e2FmtVal(e, e->fn->args[in->arg_off + k], a[k]);

  switch (in->kind) {
    case V2_OP_NONHELPER: {
      e2EmitLhs(e, in);
      if (e->c->p->stage == GPU_PIXEL) {
        textAdd(e->out, "!simd_is_helper_thread()%s;\n", (e->c->p->flags & GPU_F_STIPPLE) ? " && covered_" : "");
      } else if (e->c->p->stage == GPU_MESH) {
        unsigned prod = e->c->p->group[0] * e->c->p->group[1] * e->c->p->group[2];
        textAdd(e->out, "index_ < %uu;\n", prod);
      } else {
        unsigned g0 = e->c->p->group[0] ? e->c->p->group[0] : 1u;
        unsigned g1 = e->c->p->group[1] ? e->c->p->group[1] : 1u;
        unsigned g2 = e->c->p->group[2] ? e->c->p->group[2] : 1u;
        unsigned prod = g0 * g1 * g2;
        const char *gz = (e->c->tg64 && e->c->waveSplit > 1u) ? "gz_" : "group_.z";
        if (g1 == 1u && g2 == 1u) {
          textAdd(e->out, "index_ < %uu && (env.dispatch[0] == 0u || ((group_.x + env.group_base[0]) * %uu + index_ < env.dispatch[0] && (group_.y + env.group_base[1]) < env.dispatch[1] && (%s + env.group_base[2]) < env.dispatch[2]));\n", prod, g0, gz);
        } else {
          textAdd(e->out, "index_ < %uu && (env.dispatch[0] == 0u || ((group_.x + env.group_base[0]) * %uu + ", prod, g0);
          e2EmitPlace(e->out, e->c, e->fn->uses_quads, "index_", 0u);
          textAdd(e->out, " < env.dispatch[0] && (group_.y + env.group_base[1]) * %uu + ", g1);
          e2EmitPlace(e->out, e->c, e->fn->uses_quads, "index_", 1u);
          textAdd(e->out, " < env.dispatch[1] && (%s + env.group_base[2]) * %uu + ", gz, g2);
          e2EmitPlace(e->out, e->c, e->fn->uses_quads, "index_", 2u);
          textAdd(e->out, " < env.dispatch[2]));\n");
        }
      }
      break;
    }
    case V2_OP_PSEL: {
      V2Val pv = e->fn->args[in->arg_off];
      e2EmitLhs(e, in);
      if (e->lane_pred != BDD_TRUE && pv < e->fn->nval && e->fn->val_bdd[pv] != BDD_NONE &&
          bddImplies(&e->fn->bdd, e->lane_pred, e->fn->val_bdd[pv])) {
        textAdd(e->out, "%s;\n", a[1]);
      } else {
        textAdd(e->out, "(%s ? %s : %s);\n", a[0], a[1], a[2]);
      }
      break;
    }
    case V2_OP_COPY:
      e2EmitLhs(e, in);
      textAdd(e->out, "%s;\n", a[0]);
      break;
    case V2_OP_SELECT:
      e2EmitLhs(e, in);
      textAdd(e->out, "(%s ? %s : %s);\n", a[0], a[1], a[2]);
      break;
    case V2_OP_PACK2:
      e2EmitLhs(e, in);
      textAdd(e->out, "as_type<ulong>(uint2(%s, %s));\n", a[0], a[1]);
      break;
    case V2_OP_EXTRACT_LO:
      e2EmitLhs(e, in);
      textAdd(e->out, "uint(%s);\n", a[0]);
      break;
    case V2_OP_EXTRACT_HI:
      e2EmitLhs(e, in);
      textAdd(e->out, "uint(%s >> 32);\n", a[0]);
      break;
    case V2_OP_RESULT_PART: {
      V2Val base_v = e->fn->args[in->arg_off];
      const V2Inst *bi = &e->fn->insts[e->fn->def_inst[base_v]];
      e2EmitLhs(e, in);
      if (bi->kind == V2_OP_IMG_OP) {
        textAdd(e->out, "_ip%u[%u];\n", base_v, in->aux0);
      } else if (bi->kind == V2_OP_VFETCH) {
        textAdd(e->out, "_vf%u[%u];\n", base_v, in->aux0);
      } else if (e->share_mr) {
        textAdd(e->out, "_tmr%u;\n", in->aux0);
      } else {
        textAdd(e->out, "_mr%u_%u;\n", base_v, in->aux0);
      }
      break;
    }
    case V2_OP_BOOL_NOT:   e2EmitLhs(e, in); textAdd(e->out, "!%s;\n", a[0]); break;
    case V2_OP_BOOL_AND:   e2EmitLhs(e, in); textAdd(e->out, "(%s && %s);\n", a[0], a[1]); break;
    case V2_OP_BOOL_OR:    e2EmitLhs(e, in); textAdd(e->out, "(%s || %s);\n", a[0], a[1]); break;
    case V2_OP_BOOL_XOR:   e2EmitLhs(e, in); textAdd(e->out, "(%s != %s);\n", a[0], a[1]); break;
    case V2_OP_BOOL_ANDN2: e2EmitLhs(e, in); textAdd(e->out, "(%s && !%s);\n", a[0], a[1]); break;
    case V2_OP_BOOL_ORN2:  e2EmitLhs(e, in); textAdd(e->out, "(%s || !%s);\n", a[0], a[1]); break;
    case V2_OP_BOOL_NAND:  e2EmitLhs(e, in); textAdd(e->out, "!(%s && %s);\n", a[0], a[1]); break;
    case V2_OP_BOOL_NOR:   e2EmitLhs(e, in); textAdd(e->out, "!(%s || %s);\n", a[0], a[1]); break;
    case V2_OP_BOOL_XNOR:  e2EmitLhs(e, in); textAdd(e->out, "(%s == %s);\n", a[0], a[1]); break;
    case V2_OP_WQM:
      e2EmitLhs(e, in);
      textAdd(e->out, "%s(%s);\n", e->c->p->stage == GPU_PIXEL ? "quad_any" : "g_quad_any", a[0]);
      break;
    case V2_OP_ANY: {
      uint32_t iid = (uint32_t)(in - e->fn->insts);
      if (e->skip_any && e->skip_any[iid]) break;
      e2EmitLhs(e, in);
      if (in->aux0 == 2u) textAdd(e->out, "%s;\n", a[0]);
      else if (in->aux0 == 1u) textAdd(e->out, "simd_any(%s);\n", a[0]);
      else textAdd(e->out, "ANY(%s);\n", a[0]);
      break;
    }
    case V2_OP_BALLOT:
      e2EmitLhs(e, in);
      if (in->type == V2_T_U64) textAdd(e->out, "as_type<ulong>(BALLOT64(%s));\n", a[0]);
      else if (in->aux0 == 1u) textAdd(e->out, "0u;\n"); // Wave32/Pixel quad high word is 0
      else textAdd(e->out, "BALLOT(%s);\n", a[0]);
      break;
    case V2_OP_MASK_BIT:
      e2EmitLhs(e, in);
      if (in->nargs == 2u) textAdd(e->out, "bool((((LANE < 32u ? %s : %s) >> (LANE & 31u)) & 1u));\n", a[0], a[1]);
      else textAdd(e->out, "bool((%s >> LANE) & 1u);\n", a[0]);
      break;
    case V2_OP_READFIRSTLANE: {
      V2Val ev = e->fn->args[in->arg_off + 1u];
      e2EmitLhs(e, in);
      if (ev < e->fn->nval && e->fn->val_bdd[ev] == BDD_TRUE) {
        textAdd(e->out, "SHUFFLE(%s, 0u);\n", a[0]);
      } else {
        textAdd(e->out, "v2_rfl(%s, %s);\n", a[0], a[1]);
      }
      break;
    }
    case V2_OP_READLANE:
      e2EmitLhs(e, in);
      textAdd(e->out, "SHUFFLE(%s, (%s & %uu));\n", a[0], a[1], e->fn->wave64 ? 63u : 31u);
      break;
    case V2_OP_WRITELANE:
      e2EmitLhs(e, in);
      textAdd(e->out, "(LANE == (%s & %uu) ? %s : %s);\n", a[1], e->fn->wave64 ? 63u : 31u, a[0], a[2]);
      break;
    case V2_OP_MBCNT: {
      int hi = (in->aux0 & 1u) != 0u;
      int all1 = (in->aux0 & 2u) != 0u;
      e2EmitLhs(e, in);
      if (all1) {
        textAdd(e->out, "(%s + %s);\n", hi ? "(LANE > 32u ? LANE - 32u : 0u)" : "min(LANE, 32u)", a[1]);
      } else if (hi) {
        textAdd(e->out, "(popcount(%s & (LANE >= 32u ? (1u << (LANE & 31u)) - 1u : 0u)) + %s);\n", a[0], a[1]);
      } else {
        textAdd(e->out, "(popcount(%s & (LANE >= 32u ? ~0u : (1u << (LANE & 31u)) - 1u)) + %s);\n", a[0], a[1]);
      }
      break;
    }
    case V2_OP_PERMLANE: {
      if (e->c->p->stage == GPU_VERTEX) { e2Fail(e, "unmatched vertex permlane"); break; }
      int is_x = (in->aux0 & 1u) != 0u, fi = (in->aux0 & 2u) != 0u, bc = (in->aux0 & 4u) != 0u;
      int tid = ++e->temp_id;
      textAdd(e->out, "uint _pli%d = ((LANE & 8u ? %s : %s) >> ((LANE & 7u) * 4u)) & 15u, _pll%d = (LANE & 16u%s) | _pli%d;\n",
              tid, a[2], a[1], tid, is_x ? " ^ 16u" : "", tid);
      textAdd(e->out, "uint _plv%d = LANES(%s, ushort(_pll%d));\n", tid, a[0], tid);
      V2Val pev = (in->nargs >= 4u) ? e->fn->args[in->arg_off + 3u] : V2_VAL_NONE;
      int ex_true = fi || (pev < e->fn->nval && e->fn->val_bdd[pev] == BDD_TRUE);
      if (ex_true) {
        e2EmitLhs(e, in);
        textAdd(e->out, "_plv%d;\n", tid);
      } else {
        textAdd(e->out, "bool _plc%d = LANES(ushort(%s), ushort(_pll%d)) != 0;\n", tid, a[3], tid);
        e2EmitLhs(e, in);
        textAdd(e->out, "(_plc%d ? _plv%d : %s);\n", tid, tid, bc ? "0u" : a[4]);
      }
      break;
    }
    case V2_OP_DPP: {
      if (e->c->p->stage == GPU_VERTEX) { e2Fail(e, "unmatched vertex DPP"); break; }
      int eight = (in->aux1 & 1u) != 0u, fi = (in->aux1 & 2u) != 0u, bc = (in->aux1 & 4u) != 0u;
      char lbuf[160], inbuf[96];
      e2EmitDppLane(lbuf, inbuf, in->aux0, eight);
      int tid = ++e->temp_id;
      textAdd(e->out, "uint _ds%d = LANES(%s, ushort(%s & 31u));\n", tid, a[0], lbuf);
      V2Val dev = (in->nargs >= 2u) ? e->fn->args[in->arg_off + 1u] : V2_VAL_NONE;
      int ex_true = fi || (dev < e->fn->nval && e->fn->val_bdd[dev] == BDD_TRUE);
      if (bc) {
        if (ex_true && !strcmp(inbuf, "true")) {
          e2EmitLhs(e, in);
          textAdd(e->out, "_ds%d;\n", tid);
        } else if (ex_true) {
          textAdd(e->out, "bool _dc%d = %s;\n", tid, inbuf);
          e2EmitLhs(e, in);
          textAdd(e->out, "(_dc%d ? _ds%d : 0u);\n", tid, tid);
        } else {
          textAdd(e->out, "bool _dc%d = LANES(ushort(%s), ushort(%s & 31u)) != 0 && (%s);\n", tid, a[1], lbuf, inbuf);
          e2EmitLhs(e, in);
          textAdd(e->out, "(_dc%d ? _ds%d : 0u);\n", tid, tid);
        }
      } else {
        e2EmitLhs(e, in);
        textAdd(e->out, "_ds%d;\n", tid);
      }
      break;
    }
    case V2_OP_DPP_VALID: {
      if (e->c->p->stage == GPU_VERTEX) { e2Fail(e, "unmatched vertex DPP"); break; }
      int eight = (in->aux1 & 1u) != 0u, fi = (in->aux1 & 2u) != 0u, bc = (in->aux1 & 4u) != 0u, has_en = (in->aux1 & 8u) != 0u;
      char lbuf[160], inbuf[96];
      e2EmitDppLane(lbuf, inbuf, in->aux0, eight);
      int tid = ++e->temp_id;
      if (has_en) textAdd(e->out, "bool _de%d = (((0x%xu >> (LANE >> 4)) & (0x%xu >> ((LANE >> 2) & 3u)) & 1u) != 0u);\n",
                          tid, in->aux0 >> 28, (in->aux0 >> 24) & 15u);
      else textAdd(e->out, "const bool _de%d = true;\n", tid);
      V2Val dev = (in->nargs >= 1u) ? e->fn->args[in->arg_off] : V2_VAL_NONE;
      int ex_true = fi || (dev < e->fn->nval && e->fn->val_bdd[dev] == BDD_TRUE);
      if (bc) {
        e2EmitLhs(e, in);
        textAdd(e->out, "_de%d;\n", tid);
      } else {
        if (ex_true) textAdd(e->out, "bool _dv%d = %s;\n", tid, inbuf);
        else textAdd(e->out, "bool _dv%d = LANES(ushort(%s), ushort(%s & 31u)) != 0 && (%s);\n", tid, a[0], lbuf, inbuf);
        e2EmitLhs(e, in);
        textAdd(e->out, "(_de%d && _dv%d);\n", tid, tid);
      }
      break;
    }
    case V2_OP_PIXEL_REDUCE: {
      if (in->aux0 & 0x100u) {
        static const char *const kXOp[8] = {
          "min(%s, %s)", "max(%s, %s)",
          "uint(min(as_type<int>(%s), as_type<int>(%s)))", "uint(max(as_type<int>(%s), as_type<int>(%s)))",
          "(%s | %s)", "(%s & %s)", "(%s ^ %s)", "(%s + %s)"
        };
        unsigned ri = (in->aux0 & 0xffu) < 8u ? (in->aux0 & 0xffu) : 7u;
        int tid = ++e->temp_id;
        textAdd(e->out, "const uint _rs%d = simd_shuffle(%s, 0u); const uint _rb%d = xp_ * XCHG_BANK; xp_ ^= 1u; if (simd_ == 0u) xchg_[_rb%d + sg_] = _rs%d; threadgroup_barrier(mem_flags::mem_threadgroup);\n",
                tid, a[0], tid, tid, tid);
        char r0[48], r1[48];
        snprintf(r0, sizeof r0, "xchg_[_rb%d]", tid);
        snprintf(r1, sizeof r1, "xchg_[_rb%d + 1u]", tid);
        e2EmitLhs(e, in);
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wformat-nonliteral"
#pragma clang diagnostic ignored "-Wformat-security"
        textAdd(e->out, kXOp[ri], r0, r1);
#pragma clang diagnostic pop
        textAdd(e->out, ";\n");
        break;
      }
      static const char *const kFn[10] = { "simd_min","simd_max","simd_min","simd_max","simd_or","simd_and","simd_xor","simd_sum","simd_min","simd_max" };
      static const char *const kTy[10] = { "uint","uint","int","int","uint","uint","uint","uint","float","float" };
      unsigned ri = in->aux0 < 10u ? in->aux0 : 0u;
      e2EmitLhs(e, in);
      if (!strcmp(kTy[ri], "uint")) textAdd(e->out, "%s(%s);\n", kFn[ri], a[0]);
      else textAdd(e->out, "as_type<uint>(%s(as_type<%s>(%s)));\n", kFn[ri], kTy[ri], a[0]);
      break;
    }
    case V2_OP_CARRY_ADD:
    case V2_OP_CARRY_SUB: {
      int is_sub = (in->kind == V2_OP_CARRY_SUB);
      int has_ci = (in->aux0 != 0u);
      e2EmitLhs(e, in);
      if (has_ci) textAdd(e->out, "(%s %c %s %c uint(%s));\n", a[0], is_sub ? '-' : '+', a[1], is_sub ? '-' : '+', a[2]);
      else textAdd(e->out, "(%s %c %s);\n", a[0], is_sub ? '-' : '+', a[1]);
      break;
    }
    case V2_OP_CARRY_OUT: {
      e2EmitLhs(e, in);
      if (in->aux0 == V2_VSUB_MAD_U64_U32) {
        textAdd(e->out, "(%s < (ulong(%s) * ulong(%s)));\n", a[2], a[0], a[1]);
      } else {
        int is_sub = (in->aux0 & 1u) != 0u, has_ci = (in->aux0 & 2u) != 0u;
        if (is_sub) {
          if (has_ci) textAdd(e->out, "(%s > %s || (%s && %s == %s));\n", a[1], a[0], a[3], a[1], a[0]);
          else textAdd(e->out, "(%s > %s);\n", a[1], a[0]);
        } else {
          if (has_ci) textAdd(e->out, "(%s < %s || (%s && %s == %s));\n", a[2], a[0], a[3], a[2], a[0]);
          else textAdd(e->out, "(%s < %s);\n", a[2], a[0]);
        }
      }
      break;
    }
    case V2_OP_SALU: {
      if ((in->aux0 >= V2_SSUB_AND32 && in->aux0 <= V2_SSUB_NOT32) ||
          (in->aux0 >= V2_SSUB_AND64 && in->aux0 <= V2_SSUB_NOT64)) {
        unsigned sub = (in->aux0 >= V2_SSUB_AND64) ? (in->aux0 - V2_SSUB_AND64) : (in->aux0 - V2_SSUB_AND32);
        e2EmitLhs(e, in);
        switch (sub) {
          case 0u: textAdd(e->out, "(%s & %s);\n", a[0], a[1]); break;
          case 1u: textAdd(e->out, "(%s | %s);\n", a[0], a[1]); break;
          case 2u: textAdd(e->out, "(%s ^ %s);\n", a[0], a[1]); break;
          case 3u: textAdd(e->out, "(%s & ~%s);\n", a[0], a[1]); break;
          case 4u: textAdd(e->out, "(%s | ~%s);\n", a[0], a[1]); break;
          case 5u: textAdd(e->out, "~(%s & %s);\n", a[0], a[1]); break;
          case 6u: textAdd(e->out, "~(%s | %s);\n", a[0], a[1]); break;
          case 7u: textAdd(e->out, "~(%s ^ %s);\n", a[0], a[1]); break;
          case 8u: textAdd(e->out, "~%s;\n", a[0]); break;
        }
        break;
      }
      if (in->aux0 >= (uint32_t)V2_NSCALAR_ROWS) { e2Fail(e, "bad SALU aux0 %u", in->aux0); break; }
      const V2ScalarRow *sr = &v2ScalarRows[in->aux0];
      char ta[96] = "", tb[96] = "", td[96] = "", tr[96] = "", tscc[64] = "";
      unsigned n = (unsigned)strlen(sr->type) - 1u;
      unsigned ai = 0u;
      int sopk = (sr->type[1] == 'd');
      if (sopk) {
        snprintf(td, sizeof td, "%s", a[ai++]);
        if (n >= 2u) snprintf(tb, sizeof tb, "%s", a[ai++]);
      } else {
        if (n >= 1u) {
          char t0 = sr->type[1];
          if (t0 == 'u' || t0 == 'U') snprintf(ta, sizeof ta, "%s", a[ai++]);
          else snprintf(ta, sizeof ta, "as_type<%s>(%s)", e2CName(t0), a[ai++]);
        }
        if (n >= 2u) {
          char t1 = sr->type[2];
          if (t1 == 'u' || t1 == 'U') snprintf(tb, sizeof tb, "%s", a[ai++]);
          else snprintf(tb, sizeof tb, "as_type<%s>(%s)", e2CName(t1), a[ai++]);
        }
        if (sr->expr && strstr(sr->expr, "d ") == sr->expr && ai < in->nargs) snprintf(td, sizeof td, "%s", a[ai++]);
      }
      if (sr->expr && strstr(sr->expr, "scc") && ai < in->nargs) snprintf(tscc, sizeof tscc, "%s", a[ai++]);
      e2EmitLhs(e, in);
      if (in->aux1 == 1u || !sr->expr) {
        if (ai < in->nargs) {
          char rt = sr->type[0];
          if (rt == 'i' || rt == 'L') snprintf(tr, sizeof tr, "as_type<%s>(%s)", e2CName(rt), a[ai]);
          else snprintf(tr, sizeof tr, "%s", a[ai]);
        }
        textAdd(e->out, "bool(");
        e2EmitSubst(e->out, sr->scc, ta[0]?ta:NULL, tb[0]?tb:NULL, NULL, td[0]?td:NULL, tr[0]?tr:NULL, tscc[0]?tscc:NULL);
        textAdd(e->out, ");\n");
      } else {
        char rt = sr->type[0];
        if (rt == 'i') textAdd(e->out, "uint(");
        else if (rt == 'L') textAdd(e->out, "as_type<ulong>(");
        e2EmitSubst(e->out, sr->expr, ta[0]?ta:NULL, tb[0]?tb:NULL, NULL, td[0]?td:NULL, NULL, tscc[0]?tscc:NULL);
        if (rt == 'i' || rt == 'L') textAdd(e->out, ")");
        textAdd(e->out, ";\n");
      }
      break;
    }
    case V2_OP_CMP: {
      static const char *const kFmt[18] = {
        "false", "%s < %s", "%s == %s", "%s <= %s", "%s > %s", "%s >= %s",
        "g_lg(%s, %s)", "!g_un(%s, %s)", "g_un(%s, %s)", "!(%s >= %s)", "!g_lg(%s, %s)",
        "!(%s > %s)", "!(%s <= %s)", "!(%s == %s)", "!(%s < %s)", "%s != %s", "true", "g_class(%s, %s)"
      };
      char tc = (char)(in->aux1 & 0xffu);
      uint32_t mods = in->aux1 >> 8;
      char t0 = (in->aux0 == V2_CMP_CLASS) ? 'b' : tc;
      char t1 = (in->aux0 == V2_CMP_CLASS) ? 'u' : tc;
      char m0[256], m1[256];
      e2FmtModOp(e, e->fn->args[in->arg_off], t0, v2ModNeg(mods,0), v2ModAbs(mods,0), v2ModSext(mods,0), v2ModSel(mods,0), m0);
      e2FmtModOp(e, e->fn->args[in->arg_off + 1u], t1, v2ModNeg(mods,1), v2ModAbs(mods,1), v2ModSext(mods,1), v2ModSel(mods,1), m1);
      e2EmitLhs(e, in);
      if (in->aux0 == V2_CMP_F) textAdd(e->out, "false;\n");
      else if (in->aux0 == V2_CMP_TRU) textAdd(e->out, "true;\n");
      else {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wformat-nonliteral"
#pragma clang diagnostic ignored "-Wformat-security"
        textAdd(e->out, kFmt[in->aux0], m0, m1);
#pragma clang diagnostic pop
        textAdd(e->out, ";\n");
      }
      break;
    }
    case V2_OP_MUL_LEGACY:
    case V2_OP_MAD_LEGACY:
    case V2_OP_VALU: {
      if (in->aux0 >= V2_VSUB_FMA_MIX_F32 && in->aux0 <= V2_VSUB_FMA_MIXHI_F16) {
        unsigned sel = in->aux1 & 7u, selHi = (in->aux1 >> 3) & 7u, neg = (in->aux1 >> 6) & 7u, negHi = (in->aux1 >> 9) & 7u;
        char x[3][160];
        for (int k = 0; k < 3; k++) {
          if (!((selHi >> k) & 1u)) {
            char cur[96];
            snprintf(cur, sizeof cur, "%s", a[k]);
            if ((negHi >> k) & 1u) { char t[120]; snprintf(t, sizeof t, "(%s & 0x7fffffffu)", cur); snprintf(cur, sizeof cur, "%s", t); }
            if ((neg >> k) & 1u)   { char t[140]; snprintf(t, sizeof t, "(%s ^ 0x80000000u)", cur); snprintf(cur, sizeof cur, "%s", t); }
            snprintf(x[k], sizeof x[k], "as_type<float>(%s)", cur);
          } else {
            char cur[112];
            snprintf(cur, sizeof cur, "ushort(%s%s)", a[k], ((sel >> k) & 1u) ? " >> 16" : "");
            if ((negHi >> k) & 1u) { char t[128]; snprintf(t, sizeof t, "ushort(%s & 0x7fffu)", cur); snprintf(cur, sizeof cur, "%s", t); }
            if ((neg >> k) & 1u)   { char t[144]; snprintf(t, sizeof t, "ushort(%s ^ 0x8000u)", cur); snprintf(cur, sizeof cur, "%s", t); }
            snprintf(x[k], sizeof x[k], "float(as_type<half>(%s))", cur);
          }
        }
        int clamp = (in->flags & V2_F_CLAMP) != 0u;
        int rtz = ((in->aux1 >> 12) & 1u) != 0u;
        e2EmitLhs(e, in);
        if (in->aux0 == V2_VSUB_FMA_MIX_F32) {
          if (clamp) textAdd(e->out, "as_type<uint>(g_sat(g_fma(%s, %s, %s)));\n", x[0], x[1], x[2]);
          else textAdd(e->out, "as_type<uint>(g_fma(%s, %s, %s));\n", x[0], x[1], x[2]);
        } else {
          const char *hv = rtz ? "g_rtz" : "half";
          if (in->aux0 == V2_VSUB_FMA_MIXLO_F16)
            textAdd(e->out, "(%s & 0xffff0000u) | uint(as_type<ushort>(%s(%s(g_fma(%s, %s, %s)))));\n", a[3], clamp?"g_sat":"", hv, x[0], x[1], x[2]);
          else
            textAdd(e->out, "(%s & 0xffffu) | uint(as_type<ushort>(%s(%s(g_fma(%s, %s, %s))))) << 16;\n", a[3], clamp?"g_sat":"", hv, x[0], x[1], x[2]);
        }
        break;
      }
      if (in->aux0 >= V2_VSUB_PK_BASE && in->aux0 < V2_VSUB_PK_BASE + (uint32_t)V2_NPK_ROWS) {
        const V2PkRow *pr = &v2PkRows[in->aux0 - V2_VSUB_PK_BASE];
        unsigned sel = in->aux1 & 7u, selHi = (in->aux1 >> 3) & 7u, neg = (in->aux1 >> 6) & 7u, negHi = (in->aux1 >> 9) & 7u;
        int rtz = ((in->aux1 >> 12) & 1u) != 0u, clamp = (in->flags & V2_F_CLAMP) != 0u;
        char p[3][192];
        for (int k = 0; k < pr->n; k++) {
          int lo_up = (sel >> k) & 1u, hi_up = (selHi >> k) & 1u;
          int n_lo = (neg >> k) & 1u, n_hi = (negHi >> k) & 1u;
          if (!lo_up && hi_up) {
            uint32_t nm = (n_lo ? 0x00008000u : 0u) | (n_hi ? 0x80000000u : 0u);
            if (nm) snprintf(p[k], sizeof p[k], "as_type<%s>((%s) ^ 0x%xu)", pr->ty, a[k], nm);
            else snprintf(p[k], sizeof p[k], "as_type<%s>(%s)", pr->ty, a[k]);
          } else {
            const char *sw = (!lo_up && !hi_up) ? "xx" : (lo_up && hi_up) ? "yy" : "yx";
            if (n_lo || n_hi) snprintf(p[k], sizeof p[k], "as_type<%s>(as_type<ushort2>(%s).%s ^ ushort2(0x%xu, 0x%xu))", pr->ty, a[k], sw, n_lo?0x8000u:0u, n_hi?0x8000u:0u);
            else snprintf(p[k], sizeof p[k], "as_type<%s>(%s).%s", pr->ty, a[k], sw);
          }
        }
        const char *ex = (rtz && pr->zero_e) ? pr->zero_e : pr->near_e;
        e2EmitLhs(e, in);
        textAdd(e->out, "as_type<uint>(%s", clamp ? "g_sat(" : "");
        e2EmitSubst(e->out, ex, pr->n>=1?p[0]:NULL, pr->n>=2?p[1]:NULL, pr->n>=3?p[2]:NULL, NULL, NULL, NULL);
        textAdd(e->out, "%s);\n", clamp ? ")" : "");
        break;
      }
      if (in->aux0 == V2_VSUB_MAD_U64_U32) {
        e2EmitLhs(e, in);
        textAdd(e->out, "(ulong(%s) * ulong(%s) + %s);\n", a[0], a[1], a[2]);
        break;
      }
      if (in->aux0 >= (uint32_t)V2_NVECTOR_ROWS) { e2Fail(e, "bad VALU aux0 %u", in->aux0); break; }
      const V2VectorRow *vr = &v2VectorRows[in->aux0];
      char rt = vr->type[0];
      unsigned n = (unsigned)strlen(vr->type) - 1u;
      unsigned dstSel = (unsigned)(in->imm64 & 0xfu);
      unsigned dstUnused = (unsigned)((in->imm64 >> 4) & 0xfu);
      unsigned opsel = (unsigned)((in->imm64 >> 8) & 0xfu);
      int is_sdwa = ((in->imm64 >> 12) & 1u) != 0u;
      int has_old = ((in->imm64 >> 13) & 1u) != 0u;
      int use_alt = ((in->imm64 >> 14) & 1u) != 0u;
      uint32_t mods = in->aux1;
      char ops[4][256];
      for (unsigned k = 0; k < n && k < 3u; k++) {
        e2FmtModOp(e, e->fn->args[in->arg_off + k], vr->type[1 + k],
                   v2ModNeg(mods, (int)k), v2ModAbs(mods, (int)k), v2ModSext(mods, (int)k), v2ModSel(mods, (int)k), ops[k]);
      }
      if (has_old && n < in->nargs) {
        int dsel = (e2Is16(rt) && (opsel & 8u)) ? 5 : 6;
        e2FmtModOp(e, e->fn->args[in->arg_off + n], rt, 0, 0, 0, dsel, ops[3]);
      }
      // Split expr on '@' if present (pick alt after '@' when use_alt is set!)
      char expr_buf[160];
      const char *at = strchr(vr->expr, '@');
      const char *src_ex = (at && use_alt) ? (at + 1) : vr->expr;
      size_t elen = (at && !use_alt) ? (size_t)(at - vr->expr) : strlen(src_ex);
      if (elen >= sizeof expr_buf) elen = sizeof expr_buf - 1u;
      memcpy(expr_buf, src_ex, elen);
      expr_buf[elen] = '\0';
      // Step 5A: Discharge v_mul_legacy_f32 / v_mad_legacy_f32 / v_mac_legacy_f32 from exact SSA float-class dataflow!
      if (in->kind == V2_OP_MUL_LEGACY || in->kind == V2_OP_MAD_LEGACY) {
        unsigned ml = (unsigned)((in->imm64 >> 16) & 3u);
        if (ml != 0u) {
          int is_mul = (in->kind == V2_OP_MUL_LEGACY);
          int is_mad = !strcmp(vr->name, "v_mad_legacy_f32");
          if (ml == 1u) snprintf(expr_buf, sizeof expr_buf, "%s", is_mul ? "g_mul(a, b)" : is_mad ? "g_mad(a, b, c)" : "g_mad(a, b, d)");
          else if (ml == 2u) snprintf(expr_buf, sizeof expr_buf, "%s", is_mul ? "g_mulleg_f1(a, b)" : is_mad ? "g_madleg_f1(a, b, c)" : "g_madleg_f1(a, b, d)");
          else snprintf(expr_buf, sizeof expr_buf, "%s", is_mul ? "g_mulleg_f1(b, a)" : is_mad ? "g_madleg_f1(b, a, c)" : "g_madleg_f1(b, a, d)");
        }
      } else if (!strcmp(vr->name, "v_bfe_u32") && in->nargs >= 3u &&
                 v2ModSel(mods, 1) == 6 && !v2ModNeg(mods, 1) && !v2ModAbs(mods, 1) &&
                 v2ModSel(mods, 2) == 6 && !v2ModNeg(mods, 2) && !v2ModAbs(mods, 2)) {
        V2Val vb = e->fn->args[in->arg_off + 1u], vc = e->fn->args[in->arg_off + 2u];
        const V2Inst *ib = (vb < e->fn->nval) ? &e->fn->insts[e->fn->def_inst[vb]] : NULL;
        const V2Inst *ic = (vc < e->fn->nval) ? &e->fn->insts[e->fn->def_inst[vc]] : NULL;
        if (ib && ic && ib->kind == V2_OP_CONST && ib->type == V2_T_U32 &&
            ic->kind == V2_OP_CONST && ic->type == V2_T_U32) {
          uint32_t o = (uint32_t)ib->imm64 & 31u, w = (uint32_t)ic->imm64 & 31u;
          if (w == 0u) snprintf(expr_buf, sizeof expr_buf, "0u");
          else if (o + w >= 32u) snprintf(expr_buf, sizeof expr_buf, o ? "(a >> %uu)" : "a", o);
          else {
            uint32_t mask = (1u << w) - 1u;
            if (o) snprintf(expr_buf, sizeof expr_buf, "((a >> %uu) & 0x%xu)", o, mask);
            else snprintf(expr_buf, sizeof expr_buf, "(a & 0x%xu)", mask);
          }
        }
      }

      unsigned omod = (in->flags & V2_F_OMOD_MASK) >> V2_F_OMOD_SHIFT;
      int clamp = (in->flags & V2_F_CLAMP) != 0u;
      if (!omod && !clamp && !is_sdwa && !e2Is16(rt) && rt != 'U' && rt != 'L' && rt != 'D') {
        // Compact single-line emission (eliminates ~40% of MSL size & thousands of _vr temporaries!)
        e2EmitLhs(e, in);
        if (rt == 'f') textAdd(e->out, "_gU(");
        else if (rt == 'i') textAdd(e->out, "uint(int(");
        e2EmitSubst(e->out, expr_buf, n>=1?ops[0]:NULL, n>=2?ops[1]:NULL, n>=3?ops[2]:NULL, (has_old && n<in->nargs)?ops[3]:NULL, NULL, NULL);
        if (rt == 'f') textAdd(e->out, ")");
        else if (rt == 'i') textAdd(e->out, "))");
        textAdd(e->out, ";\n");
        break;
      }

      int tid = ++e->temp_id;
      textAdd(e->out, "%s _vr%d = ", e2CName(rt), tid);
      e2EmitSubst(e->out, expr_buf, n>=1?ops[0]:NULL, n>=2?ops[1]:NULL, n>=3?ops[2]:NULL, (has_old && n<in->nargs)?ops[3]:NULL, NULL, NULL);
      textAdd(e->out, ";\n");
      if (omod && rt == 'f') {
        textAdd(e->out, "_vr%d = g_omod(_vr%d, %s);\n", tid, tid, omod == 1u ? "2.0f" : omod == 2u ? "4.0f" : "0.5f");
      }
      if (clamp) {
        textAdd(e->out, "_vr%d = g_sat(_vr%d);\n", tid, tid);
      }
      if (rt == 'U' || rt == 'L' || rt == 'D') {
        e2EmitLhs(e, in);
        if (rt == 'L') textAdd(e->out, "as_type<ulong>(_vr%d);\n", tid);
        else textAdd(e->out, "_vr%d;\n", tid);
        break;
      }
      char bits[96];
      if (rt == 'f') snprintf(bits, sizeof bits, "as_type<uint>(_vr%d)", tid);
      else if (rt == 'i') snprintf(bits, sizeof bits, "uint(_vr%d)", tid);
      else if (e2Is16(rt)) snprintf(bits, sizeof bits, "uint(as_type<ushort>(_vr%d))", tid);
      else snprintf(bits, sizeof bits, "_vr%d", tid);

      e2EmitLhs(e, in);
      if (is_sdwa && dstSel != 6u) {
        int lo = dstSel < 4u ? (int)(8u * dstSel) : dstSel == 5u ? 16 : 0;
        int wd = dstSel < 4u ? 8 : 16;
        uint32_t m = (wd == 8 ? 0xffu : 0xffffu) << lo;
        if (dstUnused == 2u && has_old) textAdd(e->out, "((%s & 0x%xu) | ((%s) << %d & 0x%xu));\n", a[n], ~m, bits, lo, m);
        else textAdd(e->out, "((%s) << %d & 0x%xu);\n", bits, lo, m);
      } else if (e2Is16(rt) && !is_sdwa && has_old) {
        if (opsel & 8u) textAdd(e->out, "((%s & 0xffffu) | (%s) << 16);\n", a[n], bits);
        else textAdd(e->out, "((%s & 0xffff0000u) | (%s));\n", a[n], bits);
      } else {
        textAdd(e->out, "%s;\n", bits);
      }
      break;
    }
    case V2_OP_LOAD_CB: {
      uint32_t cbs = e2NbSlot(e, in->dst);
      e2EmitLhs(e, in);
      if (cbs != UINT32_MAX) {
        if (in->flags & V2_F_CONST_SPACE)
          textAdd(e->out, "V2CB_c{(constant uint *)ns_[%u].address_or_read_id, ns_[%u].byte_length};\n", cbs, cbs);
        else
          textAdd(e->out, "V2CB_d{(const device uint *)ns_[%u].address_or_read_id, ns_[%u].byte_length};\n", cbs, cbs);
      } else {
        textAdd(e->out, "%s(uint4(%s, %s, %s, %s), env);\n",
                (in->flags & V2_F_CONST_SPACE) ? "v2_load_cb_c" : "v2_load_cb_d", a[0], a[1], a[2], a[3]);
      }
      break;
    }
    case V2_OP_CB_LOAD: {
      unsigned cnt = in->aux0 & 0xffu;
      unsigned off = (unsigned)in->imm64;
      V2Val hval = e->fn->args[in->arg_off];
      uint32_t cbs = e2NbSlot(e, hval);
      if (cbs != UINT32_MAX && e2NbIsNull(e, cbs)) {
        e2EmitLhs(e, in); textAdd(e->out, "0u;");
        if (e->share_mr) {
          for (unsigned k = 1u; k < cnt; k++) textAdd(e->out, " _tmr%u = 0u;", k);
          textAdd(e->out, "\n");
        } else {
          textAdd(e->out, "\n");
          for (unsigned k = 1u; k < cnt; k++) textAdd(e->out, "const uint _mr%u_%u = 0u;\n", in->dst, k);
        }
        break;
      }
      int cb_const = (hval < e->fn->nval && (e->fn->insts[e->fn->def_inst[hval]].flags & V2_F_CONST_SPACE)) ? 1 : 0;
      const char *csfx = cb_const ? "_c" : "_d";
      const char *cbfn = (cbs != UINT32_MAX) ? "v2_nb_cb" : "v2_cb";
      if (in->aux1 == 1u && e2CbInside(e, cbs, off, cnt)) cbfn = "v2_nb_cbi";
      char cbarg[64];
      if (cbs != UINT32_MAX) snprintf(cbarg, sizeof cbarg, "ns_[%u]", cbs);
      else snprintf(cbarg, sizeof cbarg, "%s", a[0]);
      char obuf[96];
      if (in->aux1 == 1u) snprintf(obuf, sizeof obuf, "%uu", off);
      else snprintf(obuf, sizeof obuf, "(%s + %uu)", a[1], off);
      if (cnt == 1u) {
        e2EmitLhs(e, in);
        textAdd(e->out, "%s1%s(%s, %s);\n", cbfn, csfx, cbarg, obuf);
      } else if (e->share_mr) {
        if (cnt == 2u) {
          textAdd(e->out, "_ts2 = %s2%s(%s, %s);\n", cbfn, csfx, cbarg, obuf);
          e2EmitLhs(e, in); textAdd(e->out, "_ts2.x; _tmr1 = _ts2.y;\n");
        } else {
          textAdd(e->out, "_tco = %s;\n", obuf);
          for (unsigned k = 0; k < cnt; k += 4u) {
            textAdd(e->out, "_ts4 = %s4%s(%s, _tco + %uu);\n", cbfn, csfx, cbarg, k * 4u);
            if (k == 0u) { e2EmitLhs(e, in); textAdd(e->out, "_ts4.x;"); }
            else textAdd(e->out, "_tmr%u = _ts4.x;", k);
            if (k + 1u < cnt) textAdd(e->out, " _tmr%u = _ts4.y;", k + 1u);
            if (k + 2u < cnt) textAdd(e->out, " _tmr%u = _ts4.z;", k + 2u);
            if (k + 3u < cnt) textAdd(e->out, " _tmr%u = _ts4.w;", k + 3u);
            textAdd(e->out, "\n");
          }
        }
      } else if (cnt == 2u) {
        textAdd(e->out, "const uint2 _cb%u = %s2%s(%s, %s);\n", in->dst, cbfn, csfx, cbarg, obuf);
        e2EmitLhs(e, in); textAdd(e->out, "_cb%u.x;\n", in->dst);
        textAdd(e->out, "const uint _mr%u_1 = _cb%u.y;\n", in->dst, in->dst);
      } else {
        textAdd(e->out, "const uint _co%u = %s;\n", in->dst, obuf);
        for (unsigned k = 0; k < cnt; k += 4u) {
          textAdd(e->out, "const uint4 _cb%u_%u = %s4%s(%s, _co%u + %uu);\n", in->dst, k / 4u, cbfn, csfx, cbarg, in->dst, k * 4u);
        }
        e2EmitLhs(e, in); textAdd(e->out, "_cb%u_0.x;\n", in->dst);
        for (unsigned k = 1u; k < cnt; k++) {
          textAdd(e->out, "const uint _mr%u_%u = _cb%u_%u.%c;\n", in->dst, k, in->dst, k / 4u, "xyzw"[k & 3u]);
        }
      }
      break;
    }
    case V2_OP_LOAD_WB: {
      e2EmitLhs(e, in);
      textAdd(e->out, "v2_winbase_u(as_type<ulong>(uint2(%s, %s)), WINDOW);\n", a[0], a[1]);
      break;
    }
    case V2_OP_WB_LOAD: {
      unsigned cnt = in->aux0 & 0xffu;
      int zero_so = (in->aux1 != 0u);
      int64_t off = (int64_t)in->imm64;
      int fast_hu = zero_so && !e->fn->has_getpc && off >= 0 && (off + (int64_t)cnt * 4) < 65536 && ((off & 3) == 0);
      int use_v2_dyn = !fast_hu && e->c->p->words < 32768u;
      const char *sfx = fast_hu ? "_hu" : "_hu_dyn";
      if (e->share_mr) {
        if (cnt == 1u) {
          e2EmitLhs(e, in);
          if (fast_hu) textAdd(e->out, "v2_wb1_hu(%s, %uu);\n", a[0], (unsigned)off);
          else if (use_v2_dyn) textAdd(e->out, "v2_wb1_dyn(%s, ulong(%s) + ulong(long(%lld)), env);\n", a[0], a[1], (long long)off);
          else textAdd(e->out, "g_sload1_hu_dyn(%s, ulong(%s) + ulong(long(%lld)), WINDOW);\n", a[0], a[1], (long long)off);
        } else if (cnt == 2u) {
          if (fast_hu) textAdd(e->out, "_ts2 = v2_wb2_hu(%s, %uu);\n", a[0], (unsigned)off);
          else if (use_v2_dyn) textAdd(e->out, "_ts2 = v2_wb2_dyn(%s, ulong(%s) + ulong(long(%lld)), env);\n", a[0], a[1], (long long)off);
          else textAdd(e->out, "_ts2 = g_sload2_hu_dyn(%s, ulong(%s) + ulong(long(%lld)), WINDOW);\n", a[0], a[1], (long long)off);
          e2EmitLhs(e, in); textAdd(e->out, "_ts2.x; _tmr1 = _ts2.y;\n");
        } else {
          for (unsigned k = 0; k < cnt; k += 4u) {
            if (fast_hu) textAdd(e->out, "_ts4 = v2_wb4_hu(%s, %uu);\n", a[0], (unsigned)(off + (int64_t)k * 4));
            else if (use_v2_dyn) textAdd(e->out, "_ts4 = v2_wb4_dyn(%s, ulong(%s) + ulong(long(%lld)), env);\n", a[0], a[1], (long long)(off + (int64_t)k * 4));
            else textAdd(e->out, "_ts4 = g_sload4_hu_dyn(%s, ulong(%s) + ulong(long(%lld)), WINDOW);\n", a[0], a[1], (long long)(off + (int64_t)k * 4));
            if (k == 0u) { e2EmitLhs(e, in); textAdd(e->out, "_ts4.x;"); }
            else textAdd(e->out, "_tmr%u = _ts4.x;", k);
            if (k + 1u < cnt) textAdd(e->out, " _tmr%u = _ts4.y;", k + 1u);
            if (k + 2u < cnt) textAdd(e->out, " _tmr%u = _ts4.z;", k + 2u);
            if (k + 3u < cnt) textAdd(e->out, " _tmr%u = _ts4.w;", k + 3u);
            textAdd(e->out, "\n");
          }
        }
      } else {
        if (cnt == 1u) {
          e2EmitLhs(e, in);
          if (fast_hu) textAdd(e->out, "v2_wb1_hu(%s, %uu);\n", a[0], (unsigned)off);
          else if (use_v2_dyn) textAdd(e->out, "v2_wb1_dyn(%s, ulong(%s) + ulong(long(%lld)), env);\n", a[0], a[1], (long long)off);
          else textAdd(e->out, "g_sload1%s(%s, ulong(%s) + ulong(long(%lld)), WINDOW);\n", sfx, a[0], a[1], (long long)off);
        } else if (cnt == 2u) {
          if (fast_hu) textAdd(e->out, "const uint2 _wr%u = v2_wb2_hu(%s, %uu);\n", in->dst, a[0], (unsigned)off);
          else if (use_v2_dyn) textAdd(e->out, "const uint2 _wr%u = v2_wb2_dyn(%s, ulong(%s) + ulong(long(%lld)), env);\n", in->dst, a[0], a[1], (long long)off);
          else textAdd(e->out, "const uint2 _wr%u = g_sload2%s(%s, ulong(%s) + ulong(long(%lld)), WINDOW);\n", in->dst, sfx, a[0], a[1], (long long)off);
          e2EmitLhs(e, in); textAdd(e->out, "_wr%u.x;\n", in->dst);
          textAdd(e->out, "const uint _mr%u_1 = _wr%u.y;\n", in->dst, in->dst);
        } else {
          for (unsigned k = 0; k < cnt; k += 4u) {
            if (fast_hu) textAdd(e->out, "const uint4 _wr%u_%u = v2_wb4_hu(%s, %uu);\n", in->dst, k/4u, a[0], (unsigned)(off + (int64_t)k * 4));
            else if (use_v2_dyn) textAdd(e->out, "const uint4 _wr%u_%u = v2_wb4_dyn(%s, ulong(%s) + ulong(long(%lld)), env);\n", in->dst, k/4u, a[0], a[1], (long long)(off + (int64_t)k * 4));
            else textAdd(e->out, "const uint4 _wr%u_%u = g_sload4%s(%s, ulong(%s) + ulong(long(%lld)), WINDOW);\n", in->dst, k/4u, sfx, a[0], a[1], (long long)(off + (int64_t)k * 4));
          }
          e2EmitLhs(e, in); textAdd(e->out, "_wr%u_0.x;\n", in->dst);
          for (unsigned k = 1u; k < cnt; k++)
            textAdd(e->out, "const uint _mr%u_%u = _wr%u_%u.%c;\n", in->dst, k, in->dst, k/4u, "xyzw"[k & 3u]);
        }
      }
      break;
    }
    case V2_OP_SMEM_LOAD: {
      unsigned cnt = in->aux0 & 0xffu;
      int is_buf = (in->aux0 & 0x100u) != 0u;
      int coh = (in->flags & V2_F_COHERENT) != 0u;
      int unif = (in->flags & V2_F_UNIFORM_OP) != 0u;
      int is_const = (in->flags & V2_F_CONST_SPACE) != 0u && unif;
      int is_d32 = (in->flags & V2_F_RAW_DESC) != 0u;
      int has_exec = (in->flags & V2_F_HAS_EXEC) != 0u;
      int exec_known = 1;
      char ebuf[64] = "";
      if (has_exec && in->nargs > 0u) {
        V2Val ev = e->fn->args[in->arg_off + in->nargs - 1u];
        exec_known = (e->lane_pred != BDD_TRUE && ev < e->fn->nval && e->fn->val_bdd[ev] != BDD_NONE &&
                      bddImplies(&e->fn->bdd, e->lane_pred, e->fn->val_bdd[ev]));
        e2FmtVal(e, ev, ebuf);
      }
      int64_t off = (int64_t)in->imm64;
      if (has_exec && !exec_known) {
        // Guarded divergent SMEM_LOAD (from certified waterfall flattening): inactive lanes skip memory read!
        e2EmitLhs(e, in); textAdd(e->out, "0u;");
        if (e->share_mr) {
          for (unsigned k = 1u; k < cnt; k++) textAdd(e->out, " _tmr%u = 0u;", k);
          textAdd(e->out, "\n");
        } else {
          textAdd(e->out, "\n");
          for (unsigned k = 1u; k < cnt; k++) textAdd(e->out, "uint _mr%u_%u = 0u;\n", in->dst, k);
        }
        char dst_nm[64];
        e2FmtVal(e, in->dst, dst_nm);
        textAdd(e->out, "if (%s) {\n", ebuf);
        if (is_buf) {
          const char *sfx = coh ? "_coh" : "";
          textAdd(e->out, "  uint4 _sdg = uint4(%s, %s, %s, %s); uint _sog = (%s + %uu) & ~3u;\n",
                  a[0], a[1], a[2], a[3], a[4], (unsigned)off);
          if (cnt == 1u) {
            textAdd(e->out, "  %s = g_sbuf1%s(_sdg, _sog, WINDOW);\n", dst_nm, sfx);
          } else if (cnt == 2u) {
            textAdd(e->out, "  uint2 _srg = g_sbuf2%s(_sdg, _sog, WINDOW); %s = _srg.x; ", sfx, dst_nm);
            if (e->share_mr) textAdd(e->out, "_tmr1 = _srg.y;\n");
            else textAdd(e->out, "_mr%u_1 = _srg.y;\n", in->dst);
          } else {
            for (unsigned k = 0; k < cnt; k += 4u) {
              textAdd(e->out, "  uint4 _srg%u = g_sbuf4%s(_sdg, _sog + %uu, WINDOW); ", k/4u, sfx, k*4u);
              if (k == 0u) textAdd(e->out, "%s = _srg0.x;", dst_nm);
              else if (e->share_mr) textAdd(e->out, "_tmr%u = _srg%u.x;", k, k/4u);
              else textAdd(e->out, "_mr%u_%u = _srg%u.x;", in->dst, k, k/4u);
              for (unsigned j = 1u; j < 4u && k + j < cnt; j++) {
                if (e->share_mr) textAdd(e->out, " _tmr%u = _srg%u.%c;", k + j, k/4u, "xyzw"[j]);
                else textAdd(e->out, " _mr%u_%u = _srg%u.%c;", in->dst, k + j, k/4u, "xyzw"[j]);
              }
              textAdd(e->out, "\n");
            }
          }
        } else if (is_d32 && !coh) {
          textAdd(e->out, "  const device uint *_spg = (const device uint *)(v2_xlate_d32((%s + %s + %uu) & ~3u, env));\n  %s = _spg[0];",
                  a[0], a[2], (unsigned)off, dst_nm);
          for (unsigned k = 1u; k < cnt; k++) {
            if (e->share_mr) textAdd(e->out, " _tmr%u = _spg[%u];", k, k);
            else textAdd(e->out, " _mr%u_%u = _spg[%u];", in->dst, k, k);
          }
          textAdd(e->out, "\n");
        } else {
          const char *fn1 = coh ? "g_sload1_coh" : "v2_gload1";
          const char *fn2 = coh ? "g_sload2_coh" : "v2_gload2";
          const char *fn4 = coh ? "g_sload4_coh" : "v2_gload4";
          textAdd(e->out, "  ulong _sag = (as_type<ulong>(uint2(%s, %s)) + ulong(%s) + ulong(long(%lld))) & ~3ul;\n",
                  a[0], a[1], a[2], (long long)off);
          if (cnt == 1u) {
            textAdd(e->out, "  %s = %s(_sag, WINDOW);\n", dst_nm, fn1);
          } else if (cnt == 2u) {
            textAdd(e->out, "  uint2 _srg = %s(_sag, WINDOW); %s = _srg.x; ", fn2, dst_nm);
            if (e->share_mr) textAdd(e->out, "_tmr1 = _srg.y;\n");
            else textAdd(e->out, "_mr%u_1 = _srg.y;\n", in->dst);
          } else {
            for (unsigned k = 0; k < cnt; k += 4u) {
              textAdd(e->out, "  uint4 _srg%u = %s(_sag + %uul, WINDOW); ", k/4u, fn4, k*4u);
              if (k == 0u) textAdd(e->out, "%s = _srg0.x;", dst_nm);
              else if (e->share_mr) textAdd(e->out, "_tmr%u = _srg%u.x;", k, k/4u);
              else textAdd(e->out, "_mr%u_%u = _srg%u.x;", in->dst, k, k/4u);
              for (unsigned j = 1u; j < 4u && k + j < cnt; j++) {
                if (e->share_mr) textAdd(e->out, " _tmr%u = _srg%u.%c;", k + j, k/4u, "xyzw"[j]);
                else textAdd(e->out, " _mr%u_%u = _srg%u.%c;", in->dst, k + j, k/4u, "xyzw"[j]);
              }
              textAdd(e->out, "\n");
            }
          }
        }
        textAdd(e->out, "}\n");
        break;
      }
      if (is_buf) {
        const char *sfx = coh ? "_coh" : (unif ? "_u" : "");
        if (e->share_mr) {
          textAdd(e->out, "_tbd = uint4(%s, %s, %s, %s); _tco = (%s + %uu) & ~3u;\n",
                  a[0], a[1], a[2], a[3], a[4], (unsigned)off);
          if (cnt == 1u) {
            e2EmitLhs(e, in); textAdd(e->out, "g_sbuf1%s(_tbd, _tco, WINDOW);\n", sfx);
          } else if (cnt == 2u) {
            textAdd(e->out, "_ts2 = g_sbuf2%s(_tbd, _tco, WINDOW);\n", sfx);
            e2EmitLhs(e, in); textAdd(e->out, "_ts2.x; _tmr1 = _ts2.y;\n");
          } else {
            for (unsigned k = 0; k < cnt; k += 4u) {
              textAdd(e->out, "_ts4 = g_sbuf4%s(_tbd, _tco + %uu, WINDOW);\n", sfx, k * 4u);
              if (k == 0u) { e2EmitLhs(e, in); textAdd(e->out, "_ts4.x;"); }
              else textAdd(e->out, "_tmr%u = _ts4.x;", k);
              if (k + 1u < cnt) textAdd(e->out, " _tmr%u = _ts4.y;", k + 1u);
              if (k + 2u < cnt) textAdd(e->out, " _tmr%u = _ts4.z;", k + 2u);
              if (k + 3u < cnt) textAdd(e->out, " _tmr%u = _ts4.w;", k + 3u);
              textAdd(e->out, "\n");
            }
          }
        } else {
          textAdd(e->out, "const uint4 _sd%u = uint4(%s, %s, %s, %s); const uint _so%u = (%s + %uu) & ~3u;\n",
                  in->dst, a[0], a[1], a[2], a[3], in->dst, a[4], (unsigned)off);
          if (cnt == 1u) {
            e2EmitLhs(e, in); textAdd(e->out, "g_sbuf1%s(_sd%u, _so%u, WINDOW);\n", sfx, in->dst, in->dst);
          } else if (cnt == 2u) {
            textAdd(e->out, "const uint2 _sr%u = g_sbuf2%s(_sd%u, _so%u, WINDOW);\n", in->dst, sfx, in->dst, in->dst);
            e2EmitLhs(e, in); textAdd(e->out, "_sr%u.x;\n", in->dst);
            textAdd(e->out, "const uint _mr%u_1 = _sr%u.y;\n", in->dst, in->dst);
          } else {
            for (unsigned k = 0; k < cnt; k += 4u)
              textAdd(e->out, "const uint4 _sr%u_%u = g_sbuf4%s(_sd%u, _so%u + %uu, WINDOW);\n", in->dst, k/4u, sfx, in->dst, in->dst, k*4u);
            e2EmitLhs(e, in); textAdd(e->out, "_sr%u_0.x;\n", in->dst);
            for (unsigned k = 1u; k < cnt; k++)
              textAdd(e->out, "const uint _mr%u_%u = _sr%u_%u.%c;\n", in->dst, k, in->dst, k/4u, "xyzw"[k & 3u]);
          }
        }
      } else if (is_d32 && !coh) {
        // Ultra-fast 32-bit descriptor-table load (constant space when ro_shader+unif, device otherwise!)
        const char *as = is_const ? "const constant uint *" : "const device uint *";
        const char *pv = is_const ? "_tsp" : "_tspd";
        if (e->share_mr) {
          textAdd(e->out, "%s = (%s)(v2_xlate_d32((%s + %s + %uu) & ~3u, env));\n",
                  pv, as, a[0], a[2], (unsigned)off);
          e2EmitLhs(e, in); textAdd(e->out, "%s[0];", pv);
          for (unsigned k = 1u; k < cnt; k++) textAdd(e->out, " _tmr%u = %s[%u];", k, pv, k);
          textAdd(e->out, "\n");
        } else {
          textAdd(e->out, "%s_sp%u = (%s)(v2_xlate_d32((%s + %s + %uu) & ~3u, env));\n",
                  as, in->dst, as, a[0], a[2], (unsigned)off);
          e2EmitLhs(e, in); textAdd(e->out, "_sp%u[0];\n", in->dst);
          for (unsigned k = 1u; k < cnt; k++) textAdd(e->out, "const uint _mr%u_%u = _sp%u[%u];\n", in->dst, k, in->dst, k);
        }
      } else {
        const char *fn1 = coh ? "g_sload1_coh" : (unif ? "v2_gload1_u" : "v2_gload1");
        const char *fn2 = coh ? "g_sload2_coh" : (unif ? "v2_gload2_u" : "v2_gload2");
        const char *fn4 = coh ? "g_sload4_coh" : (unif ? "v2_gload4_u" : "v2_gload4");
        if (e->share_mr) {
          textAdd(e->out, "_tsa = (as_type<ulong>(uint2(%s, %s)) + ulong(%s) + ulong(long(%lld))) & ~3ul;\n",
                  a[0], a[1], a[2], (long long)off);
          if (cnt == 1u) {
            e2EmitLhs(e, in); textAdd(e->out, "%s(_tsa, WINDOW);\n", fn1);
          } else if (cnt == 2u) {
            textAdd(e->out, "_ts2 = %s(_tsa, WINDOW);\n", fn2);
            e2EmitLhs(e, in); textAdd(e->out, "_ts2.x; _tmr1 = _ts2.y;\n");
          } else {
            for (unsigned k = 0; k < cnt; k += 4u) {
              textAdd(e->out, "_ts4 = %s(_tsa + %uul, WINDOW);\n", fn4, k * 4u);
              if (k == 0u) { e2EmitLhs(e, in); textAdd(e->out, "_ts4.x;"); }
              else textAdd(e->out, "_tmr%u = _ts4.x;", k);
              if (k + 1u < cnt) textAdd(e->out, " _tmr%u = _ts4.y;", k + 1u);
              if (k + 2u < cnt) textAdd(e->out, " _tmr%u = _ts4.z;", k + 2u);
              if (k + 3u < cnt) textAdd(e->out, " _tmr%u = _ts4.w;", k + 3u);
              textAdd(e->out, "\n");
            }
          }
        } else {
          textAdd(e->out, "const ulong _sa%u = (as_type<ulong>(uint2(%s, %s)) + ulong(%s) + ulong(long(%lld))) & ~3ul;\n",
                  in->dst, a[0], a[1], a[2], (long long)off);
          if (cnt == 1u) {
            e2EmitLhs(e, in); textAdd(e->out, "%s(_sa%u, WINDOW);\n", fn1, in->dst);
          } else if (cnt == 2u) {
            textAdd(e->out, "const uint2 _sr%u = %s(_sa%u, WINDOW);\n", in->dst, fn2, in->dst);
            e2EmitLhs(e, in); textAdd(e->out, "_sr%u.x;\n", in->dst);
            textAdd(e->out, "const uint _mr%u_1 = _sr%u.y;\n", in->dst, in->dst);
          } else {
            for (unsigned k = 0; k < cnt; k += 4u)
              textAdd(e->out, "const uint4 _sr%u_%u = %s(_sa%u + %uul, WINDOW);\n", in->dst, k/4u, fn4, in->dst, k*4u);
            e2EmitLhs(e, in); textAdd(e->out, "_sr%u_0.x;\n", in->dst);
            for (unsigned k = 1u; k < cnt; k++)
              textAdd(e->out, "const uint _mr%u_%u = _sr%u_%u.%c;\n", in->dst, k, in->dst, k/4u, "xyzw"[k & 3u]);
          }
        }
      }
      break;
    }
    case V2_OP_LOAD_BD: {
      e2EmitLhs(e, in);
      textAdd(e->out, "v2_load_bd(uint4(%s, %s, %s, %s), env);\n", a[0], a[1], a[2], a[3]);
      break;
    }
    case V2_OP_BD_LOAD: {
      const Op *op = &e->c->op[in->aux0];
      const Inst *inst = &op->i;
      unsigned cnt = in->aux1 & 0xffu, imm_off = instField(inst, 0, 12);
      uint32_t bds = e2NbSlot(e, e->fn->args[in->arg_off]);
      if (bds != UINT32_MAX && e2NbIsNull(e, bds)) {
        e2EmitLhs(e, in); textAdd(e->out, "0u;");
        if (e->share_mr) {
          for (unsigned k = 1u; k < cnt; k++) textAdd(e->out, " _tmr%u = 0u;", k);
          textAdd(e->out, "\n");
        } else {
          textAdd(e->out, "\n");
          for (unsigned k = 1u; k < cnt; k++) textAdd(e->out, "const uint _mr%u_%u = 0u;\n", in->dst, k);
        }
        break;
      }
      const char *bdfn = (bds != UINT32_MAX) ? "v2_nb_bd_load" : "v2_bd_load";
      char bdarg[64];
      if (bds != UINT32_MAX) snprintf(bdarg, sizeof bdarg, "ns_[%u]", bds);
      else snprintf(bdarg, sizeof bdarg, "%s", a[0]);
      V2Val vidx_v = e->fn->args[in->arg_off + 1u];
      int zero_idx = (vidx_v < e->fn->nval && e->fn->insts[e->fn->def_inst[vidx_v]].kind == V2_OP_CONST &&
                      e->fn->insts[e->fn->def_inst[vidx_v]].type == V2_T_U32 &&
                      (uint32_t)e->fn->insts[e->fn->def_inst[vidx_v]].imm64 == 0u);
      V2Val ev = e->fn->args[in->arg_off + 4u];
      int exec_known = (e->lane_pred != BDD_TRUE && ev < e->fn->nval && e->fn->val_bdd[ev] != BDD_NONE &&
                        bddImplies(&e->fn->bdd, e->lane_pred, e->fn->val_bdd[ev]));
      char ebuf[64];
      e2FmtVal(e, ev, ebuf);
      const int row = cnt >= 1u && cnt <= 4u && e2RowLoad(e, bds, e->fn->args[in->arg_off + 2u], e->fn->args[in->arg_off + 3u], imm_off, 4u * cnt);
      if (e->share_mr) {
        textAdd(e->out, "_tbr = uint4(0u);\n");
        if (!exec_known) textAdd(e->out, "if (%s) {\n", ebuf);
        else textAdd(e->out, "{\n");
        if (row) {
          textAdd(e->out, "  _tbr = v2_row_load<%u>(ns_[%u], %s, %uu + %s);\n", cnt, bds, a[1], imm_off, a[2]);
        } else if (zero_idx) {
          if (cnt == 1u) textAdd(e->out, "  _tbr.x = %s1_0(%s, %uu + %s, %s, LANE, env);\n", bdfn, bdarg, imm_off, a[2], a[3]);
          else if (cnt == 2u) textAdd(e->out, "  _tbr.xy = %s2_0(%s, %uu + %s, %s, LANE, env);\n", bdfn, bdarg, imm_off, a[2], a[3]);
          else if (cnt == 3u) textAdd(e->out, "  _tbr.xyz = %s3_0(%s, %uu + %s, %s, LANE, env);\n", bdfn, bdarg, imm_off, a[2], a[3]);
          else textAdd(e->out, "  _tbr = %s4_0(%s, %uu + %s, %s, LANE, env);\n", bdfn, bdarg, imm_off, a[2], a[3]);
        } else {
          if (cnt == 1u) textAdd(e->out, "  _tbr.x = %s1(%s, %s, %uu + %s, %s, LANE, env);\n", bdfn, bdarg, a[1], imm_off, a[2], a[3]);
          else if (cnt == 2u) textAdd(e->out, "  _tbr.xy = %s2(%s, %s, %uu + %s, %s, LANE, env);\n", bdfn, bdarg, a[1], imm_off, a[2], a[3]);
          else if (cnt == 3u) textAdd(e->out, "  _tbr.xyz = %s3(%s, %s, %uu + %s, %s, LANE, env);\n", bdfn, bdarg, a[1], imm_off, a[2], a[3]);
          else textAdd(e->out, "  _tbr = %s4(%s, %s, %uu + %s, %s, LANE, env);\n", bdfn, bdarg, a[1], imm_off, a[2], a[3]);
        }
        textAdd(e->out, "}\n");
        e2EmitLhs(e, in); textAdd(e->out, "_tbr.x;");
        for (unsigned k = 1u; k < cnt; k++) textAdd(e->out, " _tmr%u = _tbr.%c;", k, "xyzw"[k]);
        textAdd(e->out, "\n");
      } else {
        textAdd(e->out, "uint4 _br%u = uint4(0u);\n", in->dst);
        if (!exec_known) textAdd(e->out, "if (%s) {\n", ebuf);
        else textAdd(e->out, "{\n");
        if (row) {
          textAdd(e->out, "  _br%u = v2_row_load<%u>(ns_[%u], %s, %uu + %s);\n", in->dst, cnt, bds, a[1], imm_off, a[2]);
        } else if (zero_idx) {
          if (cnt == 1u) textAdd(e->out, "  _br%u.x = %s1_0(%s, %uu + %s, %s, LANE, env);\n", in->dst, bdfn, bdarg, imm_off, a[2], a[3]);
          else if (cnt == 2u) textAdd(e->out, "  _br%u.xy = %s2_0(%s, %uu + %s, %s, LANE, env);\n", in->dst, bdfn, bdarg, imm_off, a[2], a[3]);
          else if (cnt == 3u) textAdd(e->out, "  _br%u.xyz = %s3_0(%s, %uu + %s, %s, LANE, env);\n", in->dst, bdfn, bdarg, imm_off, a[2], a[3]);
          else textAdd(e->out, "  _br%u = %s4_0(%s, %uu + %s, %s, LANE, env);\n", in->dst, bdfn, bdarg, imm_off, a[2], a[3]);
        } else {
          if (cnt == 1u) textAdd(e->out, "  _br%u.x = %s1(%s, %s, %uu + %s, %s, LANE, env);\n", in->dst, bdfn, bdarg, a[1], imm_off, a[2], a[3]);
          else if (cnt == 2u) textAdd(e->out, "  _br%u.xy = %s2(%s, %s, %uu + %s, %s, LANE, env);\n", in->dst, bdfn, bdarg, a[1], imm_off, a[2], a[3]);
          else if (cnt == 3u) textAdd(e->out, "  _br%u.xyz = %s3(%s, %s, %uu + %s, %s, LANE, env);\n", in->dst, bdfn, bdarg, a[1], imm_off, a[2], a[3]);
          else textAdd(e->out, "  _br%u = %s4(%s, %s, %uu + %s, %s, LANE, env);\n", in->dst, bdfn, bdarg, a[1], imm_off, a[2], a[3]);
        }
        textAdd(e->out, "}\n");
        e2EmitLhs(e, in); textAdd(e->out, "_br%u.x;\n", in->dst);
        for (unsigned k = 1u; k < cnt; k++) textAdd(e->out, "const uint _mr%u_%u = _br%u.%c;\n", in->dst, k, in->dst, "xyzw"[k]);
      }
      break;
    }
    case V2_OP_BD_STORE: {
      const Op *op = &e->c->op[in->aux0];
      const Inst *inst = &op->i;
      unsigned cnt = in->aux1 & 0xffu, imm_off = instField(inst, 0, 12);
      uint32_t bds = e2NbSlot(e, e->fn->args[in->arg_off]);
      if (bds != UINT32_MAX && e2NbIsNull(e, bds)) break;
      const char *bdfn = (bds != UINT32_MAX) ? "v2_nb_bd_store" : "v2_bd_store";
      char bdarg[64];
      if (bds != UINT32_MAX) snprintf(bdarg, sizeof bdarg, "ns_[%u]", bds);
      else snprintf(bdarg, sizeof bdarg, "%s", a[0]);
      V2Val vidx_v = e->fn->args[in->arg_off + 1u];
      int zero_idx = (vidx_v < e->fn->nval && e->fn->insts[e->fn->def_inst[vidx_v]].kind == V2_OP_CONST &&
                      e->fn->insts[e->fn->def_inst[vidx_v]].type == V2_T_U32 &&
                      (uint32_t)e->fn->insts[e->fn->def_inst[vidx_v]].imm64 == 0u);
      V2Val ev = e->fn->args[in->arg_off + 4u + cnt];
      int exec_known = (e->lane_pred != BDD_TRUE && ev < e->fn->nval && e->fn->val_bdd[ev] != BDD_NONE &&
                        bddImplies(&e->fn->bdd, e->lane_pred, e->fn->val_bdd[ev]));
      char ebuf[64];
      e2FmtVal(e, ev, ebuf);
      if (!exec_known) textAdd(e->out, "if (%s) {\n", ebuf);
      else textAdd(e->out, "{\n");
      if (zero_idx) {
        if (cnt == 1u) textAdd(e->out, "  %s1_0(%s, %uu + %s, %s, LANE, %s, env);\n", bdfn, bdarg, imm_off, a[2], a[3], a[4]);
        else if (cnt == 2u) textAdd(e->out, "  %s2_0(%s, %uu + %s, %s, LANE, uint2(%s, %s), env);\n", bdfn, bdarg, imm_off, a[2], a[3], a[4], a[5]);
        else if (cnt == 3u) textAdd(e->out, "  %s3_0(%s, %uu + %s, %s, LANE, uint3(%s, %s, %s), env);\n", bdfn, bdarg, imm_off, a[2], a[3], a[4], a[5], a[6]);
        else textAdd(e->out, "  %s4_0(%s, %uu + %s, %s, LANE, uint4(%s, %s, %s, %s), env);\n", bdfn, bdarg, imm_off, a[2], a[3], a[4], a[5], a[6], a[7]);
      } else {
        if (cnt == 1u) textAdd(e->out, "  %s1(%s, %s, %uu + %s, %s, LANE, %s, env);\n", bdfn, bdarg, a[1], imm_off, a[2], a[3], a[4]);
        else if (cnt == 2u) textAdd(e->out, "  %s2(%s, %s, %uu + %s, %s, LANE, uint2(%s, %s), env);\n", bdfn, bdarg, a[1], imm_off, a[2], a[3], a[4], a[5]);
        else if (cnt == 3u) textAdd(e->out, "  %s3(%s, %s, %uu + %s, %s, LANE, uint3(%s, %s, %s), env);\n", bdfn, bdarg, a[1], imm_off, a[2], a[3], a[4], a[5], a[6]);
        else textAdd(e->out, "  %s4(%s, %s, %uu + %s, %s, LANE, uint4(%s, %s, %s, %s), env);\n", bdfn, bdarg, a[1], imm_off, a[2], a[3], a[4], a[5], a[6], a[7]);
      }
      textAdd(e->out, "}\n");
      break;
    }
    case V2_OP_BUF_LOAD: {
      const Op *op = &e->c->op[in->aux0];
      const Inst *inst = &op->i;
      const char *nm = inst->row->name, *rest = strchr(nm, '_') + 1;
      unsigned cnt = in->aux1 & 0xffu, imm_off = instField(inst, 0, 12);
      int is_d16 = (in->aux1 & 0x100u) != 0u;
      int has_old_d16 = (in->aux1 & 0x200u) != 0u;
      int coh = (in->flags & V2_F_COHERENT) != 0u;
      int typed = (inst->row->enc == E_MTBUF);
      unsigned nregs = is_d16 ? ((cnt + 1u) / 2u) : cnt;
      V2Val ev = e->fn->args[in->arg_off + in->nargs - 1u];
      int exec_known = (e->lane_pred != BDD_TRUE && ev < e->fn->nval && e->fn->val_bdd[ev] != BDD_NONE &&
                        bddImplies(&e->fn->bdd, e->lane_pred, e->fn->val_bdd[ev]));
      char ebuf[64];
      e2FmtVal(e, ev, ebuf);
      uint32_t fo = 0u, fs = 0u;   // an element of plain dwords, read from its start: no other format, no part beyond the element
      const int whole = !is_d16 && !typed && !coh && !strncmp(rest, "load_format_", 12) && e2ConstU32(e, e->fn->args[in->arg_off + 5u], &fo) && !(fo + imm_off) &&
                        e2ConstU32(e, e->fn->args[in->arg_off + 6u], &fs) && !fs && cnt >= 1u;
      const int plain = !whole ? 0 : cnt <= e2PlainLoad(e, in, 0u) ? 1 : cnt <= e2PlainLoad(e, in, 1u) ? 2 : 0;
      if (e->share_mr) {
        textAdd(e->out, "_tbr = uint4(0u);\n");
        if (!exec_known) textAdd(e->out, "if (%s) {\n", ebuf);
        else textAdd(e->out, "{\n");
        textAdd(e->out, "  _tbd = uint4(%s, %s, %s, %s);\n", a[0], a[1], a[2], a[3]);
        if (plain) {
          textAdd(e->out, "  _tbr = v2_%s_fetch<%u>(_tbd, %s, 0u, env);\n", plain == 2 ? "half" : "plain", cnt, a[4]);
        } else if (!is_d16 && !typed && !strncmp(rest, "load_format_", 12)) {
          textAdd(e->out, "  _tbr = v2_fetchD_fast(_tbd, %s, %uu + %s, %s, LANE, %uu, env);\n",
                  a[4], imm_off, a[5], a[6], cnt);
        } else if (!strncmp(rest, "load_format_", 12)) {
          textAdd(e->out, "  Buf _bf = g_buf(_tbd, %s, %uu + %s, %s, LANE, WINDOW);\n", a[4], imm_off, a[5], a[6]);
          char fstr[64], sstr[64];
          if (typed) { snprintf(fstr, sizeof fstr, "%uu", instField(inst, 19, 7)); snprintf(sstr, sizeof sstr, "0xfacu"); }
          else { snprintf(fstr, sizeof fstr, "(_tbd.w >> 12 & 0x7fu)"); snprintf(sstr, sizeof sstr, "(_tbd.w & 0xfffu)"); }
          if (!is_d16) {
            textAdd(e->out, "  _tbr = g_fetchD(%s, %s, _bf, %uu, WINDOW);\n", fstr, sstr, cnt);
          } else if (!typed && cnt == 4u) {
            textAdd(e->out, "  uint2 _d2 = g_fetchD16_4(%s, %s, _bf, WINDOW); _tbr.xy = _d2;\n", fstr, sstr);
          } else if (!typed && cnt == 2u) {
            textAdd(e->out, "  _tbr.x = g_fetchD16_2(%s, %s, _bf, WINDOW);\n", fstr, sstr);
          } else {
            char old_b[64] = "0u";
            if (has_old_d16) e2FmtVal(e, e->fn->args[in->arg_off + 7u], old_b);
            textAdd(e->out, "  uint4 _fr = g_fetchD(%s, %s, _bf, %uu, WINDOW);\n", fstr, sstr, cnt);
            for (unsigned k = 0; k < cnt; k += 2u) {
              if (k + 1u < cnt) textAdd(e->out, "  _tbr[%u] = g_d16(%s, _fr[%u]) | (g_d16(%s, _fr[%u]) << 16);\n", k/2u, fstr, k, fstr, k+1u);
              else textAdd(e->out, "  _tbr[%u] = (%s & 0xffff0000u) | g_d16(%s, _fr[%u]);\n", k/2u, old_b, fstr, k);
            }
          }
        } else if (!strncmp(rest, "load_dword", 10)) {
          if (!coh && cnt >= 1u && cnt <= 4u) {
            if (cnt == 1u) textAdd(e->out, "  _tbr.x = v2_bload1_fast(_tbd, %s, %uu + %s, %s, LANE, env);\n", a[4], imm_off, a[5], a[6]);
            else if (cnt == 2u) textAdd(e->out, "  _tbr.xy = v2_bload2_fast(_tbd, %s, %uu + %s, %s, LANE, env);\n", a[4], imm_off, a[5], a[6]);
            else if (cnt == 3u) textAdd(e->out, "  _tbr.xyz = v2_bload3_fast(_tbd, %s, %uu + %s, %s, LANE, env);\n", a[4], imm_off, a[5], a[6]);
            else textAdd(e->out, "  _tbr = v2_bload4_fast(_tbd, %s, %uu + %s, %s, LANE, env);\n", a[4], imm_off, a[5], a[6]);
          } else {
            textAdd(e->out, "  Buf _bf = g_buf(_tbd, %s, %uu + %s, %s, LANE, WINDOW);\n", a[4], imm_off, a[5], a[6]);
            if (cnt == 1u) textAdd(e->out, "  _tbr.x = g_load%s(_bf, 0u, WINDOW);\n", coh?"_coh":"");
            else if (cnt == 2u) textAdd(e->out, "  _tbr.xy = g_load_x2%s(_bf, WINDOW);\n", coh?"_coh":"");
            else if (cnt == 3u) textAdd(e->out, "  _tbr.xyz = g_load_x3%s(_bf, WINDOW);\n", coh?"_coh":"");
            else textAdd(e->out, "  _tbr = g_load_x4%s(_bf, WINDOW);\n", coh?"_coh":"");
          }
        } else if (!strcmp(rest, "load_ubyte") || !strcmp(rest, "load_sbyte") || !strcmp(rest, "load_ushort") || !strcmp(rest, "load_sshort")) {
          textAdd(e->out, "  Buf _bf = g_buf(_tbd, %s, %uu + %s, %s, LANE, WINDOW);\n", a[4], imm_off, a[5], a[6]);
          if (!strcmp(rest, "load_ubyte")) textAdd(e->out, "  _tbr.x = g_load1%s(_bf, WINDOW);\n", coh?"_coh":"");
          else if (!strcmp(rest, "load_sbyte")) textAdd(e->out, "  _tbr.x = uint(int(g_load1%s(_bf, WINDOW) << 24) >> 24);\n", coh?"_coh":"");
          else if (!strcmp(rest, "load_ushort")) textAdd(e->out, "  _tbr.x = g_load2%s(_bf, WINDOW);\n", coh?"_coh":"");
          else textAdd(e->out, "  _tbr.x = uint(int(g_load2%s(_bf, WINDOW) << 16) >> 16);\n", coh?"_coh":"");
        } else {
          e2Fail(e, "buf load %s", nm);
        }
        textAdd(e->out, "}\n");
        e2EmitLhs(e, in); textAdd(e->out, "_tbr.x;");
        for (unsigned k = 1u; k < nregs; k++) textAdd(e->out, " _tmr%u = _tbr.%c;", k, "xyzw"[k]);
        textAdd(e->out, "\n");
        break;
      }
      textAdd(e->out, "uint4 _br%u = uint4(0u);\n", in->dst);
      if (!exec_known) textAdd(e->out, "if (%s) {\n", ebuf);
      else textAdd(e->out, "{\n");
      textAdd(e->out, "  uint4 _bd%u = uint4(%s, %s, %s, %s);\n", in->dst, a[0], a[1], a[2], a[3]);
      if (plain) {
        textAdd(e->out, "  _br%u = v2_plain_fetch<%u>(_bd%u, %s, 0u, env);\n", in->dst, cnt, in->dst, a[4]);
      } else if (!is_d16 && !typed && !strncmp(rest, "load_format_", 12)) {
        textAdd(e->out, "  _br%u = v2_fetchD_fast(_bd%u, %s, %uu + %s, %s, LANE, %uu, env);\n",
                in->dst, in->dst, a[4], imm_off, a[5], a[6], cnt);
      } else if (!strncmp(rest, "load_format_", 12)) {
        textAdd(e->out, "  Buf _bf%u = g_buf(_bd%u, %s, %uu + %s, %s, LANE, WINDOW);\n", in->dst, in->dst, a[4], imm_off, a[5], a[6]);
        char fstr[64], sstr[64];
        if (typed) { snprintf(fstr, sizeof fstr, "%uu", instField(inst, 19, 7)); snprintf(sstr, sizeof sstr, "0xfacu"); }
        else { snprintf(fstr, sizeof fstr, "(_bd%u.w >> 12 & 0x7fu)", in->dst); snprintf(sstr, sizeof sstr, "(_bd%u.w & 0xfffu)", in->dst); }
        if (!is_d16) {
          textAdd(e->out, "  _br%u = g_fetchD(%s, %s, _bf%u, %uu, WINDOW);\n", in->dst, fstr, sstr, in->dst, cnt);
        } else if (!typed && cnt == 4u) {
          textAdd(e->out, "  uint2 _d2 = g_fetchD16_4(%s, %s, _bf%u, WINDOW); _br%u.xy = _d2;\n", fstr, sstr, in->dst, in->dst);
        } else if (!typed && cnt == 2u) {
          textAdd(e->out, "  _br%u.x = g_fetchD16_2(%s, %s, _bf%u, WINDOW);\n", in->dst, fstr, sstr, in->dst);
        } else {
          char old_b[64] = "0u";
          if (has_old_d16) e2FmtVal(e, e->fn->args[in->arg_off + 7u], old_b);
          textAdd(e->out, "  uint4 _fr = g_fetchD(%s, %s, _bf%u, %uu, WINDOW);\n", fstr, sstr, in->dst, cnt);
          for (unsigned k = 0; k < cnt; k += 2u) {
            if (k + 1u < cnt) textAdd(e->out, "  _br%u[%u] = g_d16(%s, _fr[%u]) | (g_d16(%s, _fr[%u]) << 16);\n", in->dst, k/2u, fstr, k, fstr, k+1u);
            else textAdd(e->out, "  _br%u[%u] = (%s & 0xffff0000u) | g_d16(%s, _fr[%u]);\n", in->dst, k/2u, old_b, fstr, k);
          }
        }
      } else if (!strncmp(rest, "load_dword", 10)) {
        if (!coh && cnt >= 1u && cnt <= 4u) {
          if (cnt == 1u) textAdd(e->out, "  _br%u.x = v2_bload1_fast(_bd%u, %s, %uu + %s, %s, LANE, env);\n", in->dst, in->dst, a[4], imm_off, a[5], a[6]);
          else if (cnt == 2u) textAdd(e->out, "  _br%u.xy = v2_bload2_fast(_bd%u, %s, %uu + %s, %s, LANE, env);\n", in->dst, in->dst, a[4], imm_off, a[5], a[6]);
          else if (cnt == 3u) textAdd(e->out, "  _br%u.xyz = v2_bload3_fast(_bd%u, %s, %uu + %s, %s, LANE, env);\n", in->dst, in->dst, a[4], imm_off, a[5], a[6]);
          else textAdd(e->out, "  _br%u = v2_bload4_fast(_bd%u, %s, %uu + %s, %s, LANE, env);\n", in->dst, in->dst, a[4], imm_off, a[5], a[6]);
        } else {
          textAdd(e->out, "  Buf _bf%u = g_buf(_bd%u, %s, %uu + %s, %s, LANE, WINDOW);\n", in->dst, in->dst, a[4], imm_off, a[5], a[6]);
          if (cnt == 1u) textAdd(e->out, "  _br%u.x = g_load%s(_bf%u, 0u, WINDOW);\n", in->dst, coh?"_coh":"", in->dst);
          else if (cnt == 2u) textAdd(e->out, "  _br%u.xy = g_load_x2%s(_bf%u, WINDOW);\n", in->dst, coh?"_coh":"", in->dst);
          else if (cnt == 3u) textAdd(e->out, "  _br%u.xyz = g_load_x3%s(_bf%u, WINDOW);\n", in->dst, coh?"_coh":"", in->dst);
          else textAdd(e->out, "  _br%u = g_load_x4%s(_bf%u, WINDOW);\n", in->dst, coh?"_coh":"", in->dst);
        }
      } else if (!strcmp(rest, "load_ubyte") || !strcmp(rest, "load_sbyte") || !strcmp(rest, "load_ushort") || !strcmp(rest, "load_sshort")) {
        textAdd(e->out, "  Buf _bf%u = g_buf(_bd%u, %s, %uu + %s, %s, LANE, WINDOW);\n", in->dst, in->dst, a[4], imm_off, a[5], a[6]);
        if (!strcmp(rest, "load_ubyte")) textAdd(e->out, "  _br%u.x = g_load1%s(_bf%u, WINDOW);\n", in->dst, coh?"_coh":"", in->dst);
        else if (!strcmp(rest, "load_sbyte")) textAdd(e->out, "  _br%u.x = uint(int(g_load1%s(_bf%u, WINDOW) << 24) >> 24);\n", in->dst, coh?"_coh":"", in->dst);
        else if (!strcmp(rest, "load_ushort")) textAdd(e->out, "  _br%u.x = g_load2%s(_bf%u, WINDOW);\n", in->dst, coh?"_coh":"", in->dst);
        else textAdd(e->out, "  _br%u.x = uint(int(g_load2%s(_bf%u, WINDOW) << 16) >> 16);\n", in->dst, coh?"_coh":"", in->dst);
      } else {
        e2Fail(e, "buf load %s", nm);
      }
      textAdd(e->out, "}\n");
      e2EmitLhs(e, in); textAdd(e->out, "_br%u.x;", in->dst);
      if (e->share_mr) {
        for (unsigned k = 1u; k < nregs; k++) textAdd(e->out, " _tmr%u = _br%u.%c;", k, in->dst, "xyzw"[k]);
        textAdd(e->out, "\n");
      } else {
        textAdd(e->out, "\n");
        for (unsigned k = 1u; k < nregs; k++) textAdd(e->out, "const uint _mr%u_%u = _br%u.%c;\n", in->dst, k, in->dst, "xyzw"[k]);
      }
      break;
    }
    case V2_OP_BUF_STORE: {
      const Op *op = &e->c->op[in->aux0];
      const Inst *inst = &op->i;
      const char *nm = inst->row->name, *rest = strchr(nm, '_') + 1;
      unsigned cnt = in->aux1 & 0xffu, imm_off = instField(inst, 0, 12);
      int is_d16 = (in->aux1 & 0x100u) != 0u;
      int coh = (in->flags & V2_F_COHERENT) != 0u;
      int typed = (inst->row->enc == E_MTBUF);
      V2Val ev = e->fn->args[in->arg_off + in->nargs - 1u];
      int exec_known = (e->lane_pred != BDD_TRUE && ev < e->fn->nval && e->fn->val_bdd[ev] != BDD_NONE &&
                        bddImplies(&e->fn->bdd, e->lane_pred, e->fn->val_bdd[ev]));
      char ebuf[64];
      e2FmtVal(e, ev, ebuf);
      if (!exec_known) textAdd(e->out, "if (%s) {\n", ebuf);
      else textAdd(e->out, "{\n");
      textAdd(e->out, "  uint4 _bd%u = uint4(%s, %s, %s, %s);\n", in->id, a[0], a[1], a[2], a[3]);
      textAdd(e->out, "  Buf _bf%u = g_buf(_bd%u, %s, %uu + %s, %s, LANE, WINDOW);\n", in->id, in->id, a[4], imm_off, a[5], a[6]);
      if (!strncmp(rest, "store_dword", 11)) {
        const char *cs = coh ? "_coh" : "";
        if (cnt == 1u) textAdd(e->out, "  g_storew%s(_bf%u, 0u, %s, WINDOW);\n", cs, in->id, a[7]);
        else if (cnt == 2u) textAdd(e->out, "  g_storew_x2%s(_bf%u, uint2(%s, %s), WINDOW);\n", cs, in->id, a[7], a[8]);
        else if (cnt == 3u) textAdd(e->out, "  g_storew_x3%s(_bf%u, uint3(%s, %s, %s), WINDOW);\n", cs, in->id, a[7], a[8], a[9]);
        else textAdd(e->out, "  g_storew_x4%s(_bf%u, uint4(%s, %s, %s, %s), WINDOW);\n", cs, in->id, a[7], a[8], a[9], a[10]);
      } else if (!strcmp(rest, "store_byte")) {
        textAdd(e->out, "  g_storew1%s(_bf%u, %s, WINDOW);\n", coh?"_coh":"", in->id, a[7]);
      } else if (!strcmp(rest, "store_short")) {
        textAdd(e->out, "  g_storew2%s(_bf%u, %s, WINDOW);\n", coh?"_coh":"", in->id, a[7]);
      } else if (!strncmp(rest, "store_format_", 13)) {
        const int direct = e->fn->c->putDirect && !typed && !is_d16;   // one address, one range check, the usual formats first (rt.c)
        if (!direct) textAdd(e->out, "  if (!g_in_aperture(_bf%u.at)) { (void)g_host_w(_bf%u.at, WINDOW); _bf%u.room = 0u; _bf%u.first = false; }\n", in->id, in->id, in->id, in->id);
        char fstr[64], sstr[64];
        if (typed) { snprintf(fstr, sizeof fstr, "%uu", instField(inst, 19, 7)); snprintf(sstr, sizeof sstr, "0xfacu"); }
        else { snprintf(fstr, sizeof fstr, "(_bd%u.w >> 12 & 0x7fu)", in->id); snprintf(sstr, sizeof sstr, "(_bd%u.w & 0xfffu)", in->id); }
        if (is_d16 && !typed && cnt == 4u) {
          textAdd(e->out, "  g_putD16_4(%s, %s, uint2(%s, %s), _bf%u, WINDOW);\n", fstr, sstr, a[7], a[8], in->id);
        } else if (is_d16 && !typed && cnt == 2u) {
          textAdd(e->out, "  g_putD16_2(%s, %s, %s, _bf%u, WINDOW);\n", fstr, sstr, a[7], in->id);
        } else {
          char xs[4][96];
          for (unsigned k = 0; k < 4u; k++) {
            if (k < cnt) {
              if (is_d16) snprintf(xs[k], 96, "g_un16(%s, %s >> %uu)", fstr, a[7u + k / 2u], (k & 1u) * 16u);
              else snprintf(xs[k], 96, "%s", a[7u + k]);
            } else snprintf(xs[k], 96, "0u");
          }
          if (direct) {
            textAdd(e->out, "  g_putQ(%s, %s, uint4(%s, %s, %s, %s), _bf%u, g_host_w(_bf%u.at, WINDOW), WINDOW);\n", fstr, sstr, xs[0], xs[1], xs[2], xs[3], in->id, in->id);
          } else textAdd(e->out, "  g_putD(%s, %s, uint4(%s, %s, %s, %s), _bf%u, WINDOW);\n", fstr, sstr, xs[0], xs[1], xs[2], xs[3], in->id);
        }
      } else {
        e2Fail(e, "buf store %s", nm);
      }
      textAdd(e->out, "}\n");
      break;
    }
    case V2_OP_BUF_ATOMIC: {
      const Op *op = &e->c->op[in->aux0];
      const Inst *inst = &op->i;
      const char *nm = inst->row->name, *rest = strchr(nm, '_') + 1;
      unsigned imm_off = instField(inst, 0, 12);
      int is_cas = (in->aux1 & 2u) != 0u;
      V2Val ev = e->fn->args[in->arg_off + in->nargs - 1u];
      int exec_known = (e->lane_pred != BDD_TRUE && ev < e->fn->nval && e->fn->val_bdd[ev] != BDD_NONE &&
                        bddImplies(&e->fn->bdd, e->lane_pred, e->fn->val_bdd[ev]));
      char ebuf[64];
      e2FmtVal(e, ev, ebuf);
      int tid = ++e->temp_id;
      if (in->type != V2_T_VOID) textAdd(e->out, "uint _ba%d = 0u;\n", tid);
      if (!exec_known) textAdd(e->out, "if (%s) {\n", ebuf);
      else textAdd(e->out, "{\n");
      textAdd(e->out, "  Buf _bf%d = g_buf(uint4(%s, %s, %s, %s), %s, %uu + %s, %s, LANE, WINDOW);\n",
              tid, a[0], a[1], a[2], a[3], a[4], imm_off, a[5], a[6]);
      textAdd(e->out, "  if (4u <= _bf%d.room || _bf%d.first) { ulong _ap = g_host_w(_bf%d.at & ~3ul, WINDOW); if (_ap) { uint _ar = ", tid, tid, tid);
      e2EmitAtomicExpr(e, rest + 7, "_ap", a[7], is_cas ? a[8] : "0u");
      if (in->type != V2_T_VOID) textAdd(e->out, "; _ba%d = _ar; } }\n", tid);
      else textAdd(e->out, "; (void)_ar; } }\n");
      textAdd(e->out, "}\n");
      if (in->type != V2_T_VOID) { e2EmitLhs(e, in); textAdd(e->out, "_ba%d;\n", tid); }
      break;
    }
    case V2_OP_GLOBAL_LOAD: {
      const Op *op = &e->c->op[in->aux0];
      const Inst *inst = &op->i;
      const char *nm = inst->row->name, *rest = nm + 7;
      unsigned cnt = in->aux1 & 0xffu;
      int has_saddr = (in->aux1 & 0x100u) != 0u;
      int off = (int)(instField(inst, 0, 12) << 20) >> 20;
      int coh = (in->flags & V2_F_COHERENT) != 0u;
      const char *devp = coh ? "coherent(device) device" : "device";
      V2Val ev = e->fn->args[in->arg_off + in->nargs - 1u];
      int exec_known = (e->lane_pred != BDD_TRUE && ev < e->fn->nval && e->fn->val_bdd[ev] != BDD_NONE &&
                        bddImplies(&e->fn->bdd, e->lane_pred, e->fn->val_bdd[ev]));
      char ebuf[64];
      e2FmtVal(e, ev, ebuf);
      textAdd(e->out, "uint4 _gr%u = uint4(0u);\n", in->dst);
      if (!exec_known) textAdd(e->out, "if (%s) {\n", ebuf);
      else textAdd(e->out, "{\n");
      if (has_saddr) textAdd(e->out, "  ulong _gt = %s + ulong(%s) + ulong(long(%d));\n", a[0], a[1], off);
      else textAdd(e->out, "  ulong _gt = %s + ulong(long(%d));\n", a[0], off);
      if (!strncmp(rest, "load_dword", 10)) {
        if (!coh) {
          if (cnt == 1u) textAdd(e->out, "  _gr%u.x = v2_gload1(_gt, WINDOW);\n", in->dst);
          else if (cnt == 2u) textAdd(e->out, "  _gr%u.xy = v2_gload2(_gt, WINDOW);\n", in->dst);
          else if (cnt == 3u) textAdd(e->out, "  _gr%u.xyz = v2_gload3(_gt, WINDOW);\n", in->dst);
          else textAdd(e->out, "  _gr%u = v2_gload4(_gt, WINDOW);\n", in->dst);
        } else if (cnt == 1u) {
          if (e->fn->has_getpc) textAdd(e->out, "  _gr%u.x = g_word_coh(_gt, WINDOW);\n", in->dst);
          else textAdd(e->out, "  _gr%u.x = *(%s const uint *)g_host(_gt & ~3ul, WINDOW);\n", in->dst, devp);
        } else if (cnt == 2u) textAdd(e->out, "  _gr%u.xy = g_vload2_coh(_gt & ~3ul, WINDOW);\n", in->dst);
        else if (cnt == 3u) textAdd(e->out, "  _gr%u.xyz = g_vload3_coh(_gt & ~3ul, WINDOW);\n", in->dst);
        else textAdd(e->out, "  _gr%u = g_vload4_coh(_gt & ~3ul, WINDOW);\n", in->dst);
      } else if (!strcmp(rest, "load_ubyte") || !strcmp(rest, "load_sbyte") || !strcmp(rest, "load_ushort") || !strcmp(rest, "load_sshort")) {
        int wide = (strstr(rest, "short") != NULL), sgn = (rest[5] == 's');
        if (e->fn->has_getpc) {
          if (!coh) textAdd(e->out, "  uint _gx = v2_gload1(_gt, WINDOW) >> (8u * uint(_gt & %uul));\n", wide?2u:3u);
          else textAdd(e->out, "  uint _gx = g_word_coh(_gt, WINDOW) >> (8u * uint(_gt & %uul));\n", wide?2u:3u);
          if (sgn) textAdd(e->out, "  _gr%u.x = uint(int(_gx << %uu) >> %uu);\n", in->dst, wide?16u:24u, wide?16u:24u);
          else textAdd(e->out, "  _gr%u.x = _gx & %s;\n", in->dst, wide?"0xffffu":"0xffu");
        } else if (!wide && !sgn) textAdd(e->out, "  _gr%u.x = *(%s const uchar *)g_host(_gt, WINDOW);\n", in->dst, devp);
        else if (!wide && sgn) textAdd(e->out, "  _gr%u.x = uint(int(*(%s const char *)g_host(_gt, WINDOW)));\n", in->dst, devp);
        else if (wide && !sgn) textAdd(e->out, "  _gr%u.x = *(%s const ushort *)g_host(_gt & ~1ul, WINDOW);\n", in->dst, devp);
        else textAdd(e->out, "  _gr%u.x = uint(int(*(%s const short *)g_host(_gt & ~1ul, WINDOW)));\n", in->dst, devp);
      } else { e2Fail(e, "global load %s", nm); }
      textAdd(e->out, "}\n");
      e2EmitLhs(e, in); textAdd(e->out, "_gr%u.x;", in->dst);
      if (e->share_mr) {
        for (unsigned k = 1u; k < cnt; k++) textAdd(e->out, " _tmr%u = _gr%u.%c;", k, in->dst, "xyzw"[k]);
        textAdd(e->out, "\n");
      } else {
        textAdd(e->out, "\n");
        for (unsigned k = 1u; k < cnt; k++) textAdd(e->out, "const uint _mr%u_%u = _gr%u.%c;\n", in->dst, k, in->dst, "xyzw"[k]);
      }
      break;
    }
    case V2_OP_GLOBAL_STORE: {
      const Op *op = &e->c->op[in->aux0];
      const Inst *inst = &op->i;
      const char *nm = inst->row->name, *rest = nm + 7;
      unsigned cnt = in->aux1 & 0xffu;
      int has_saddr = (in->aux1 & 0x100u) != 0u;
      int off = (int)(instField(inst, 0, 12) << 20) >> 20;
      int coh = (in->flags & V2_F_COHERENT) != 0u;
      const char *devp = coh ? "coherent(device) device" : "device";
      V2Val ev = e->fn->args[in->arg_off + in->nargs - 1u];
      int exec_known = (e->lane_pred != BDD_TRUE && ev < e->fn->nval && e->fn->val_bdd[ev] != BDD_NONE &&
                        bddImplies(&e->fn->bdd, e->lane_pred, e->fn->val_bdd[ev]));
      char ebuf[64];
      e2FmtVal(e, ev, ebuf);
      if (!exec_known) textAdd(e->out, "if (%s) {\n", ebuf);
      else textAdd(e->out, "{\n");
      if (has_saddr) textAdd(e->out, "  ulong _gt = %s + ulong(%s) + ulong(long(%d));\n", a[0], a[1], off);
      else textAdd(e->out, "  ulong _gt = %s + ulong(long(%d));\n", a[0], off);
      if (!strncmp(rest, "store_dword", 11)) {
        if (cnt == 1u) textAdd(e->out, "  ulong _ga = g_host_w(_gt & ~3ul, WINDOW); if (_ga) *(%s uint *)_ga = %s;\n", devp, a[2]);
        else if (cnt == 2u) textAdd(e->out, "  g_vstorew2%s(_gt, uint2(%s, %s), WINDOW);\n", coh?"_coh":"", a[2], a[3]);
        else if (cnt == 3u) textAdd(e->out, "  g_vstorew3%s(_gt, uint3(%s, %s, %s), WINDOW);\n", coh?"_coh":"", a[2], a[3], a[4]);
        else textAdd(e->out, "  g_vstorew4%s(_gt, uint4(%s, %s, %s, %s), WINDOW);\n", coh?"_coh":"", a[2], a[3], a[4], a[5]);
      } else if (!strcmp(rest, "store_byte")) {
        textAdd(e->out, "  ulong _ga = g_host_w(_gt, WINDOW); if (_ga) *(%s uchar *)_ga = uchar(%s);\n", devp, a[2]);
      } else if (!strcmp(rest, "store_short")) {
        textAdd(e->out, "  ulong _ga = g_host_w(_gt & ~1ul, WINDOW); if (_ga) *(%s ushort *)_ga = ushort(%s);\n", devp, a[2]);
      } else { e2Fail(e, "global store %s", nm); }
      textAdd(e->out, "}\n");
      break;
    }
    case V2_OP_GLOBAL_ATOMIC: {
      const Op *op = &e->c->op[in->aux0];
      const Inst *inst = &op->i;
      const char *nm = inst->row->name, *rest = nm + 7;
      int has_saddr = (in->aux1 & 0x100u) != 0u, is_cas = (in->aux1 & 2u) != 0u;
      int off = (int)(instField(inst, 0, 12) << 20) >> 20;
      V2Val ev = e->fn->args[in->arg_off + in->nargs - 1u];
      int exec_known = (e->lane_pred != BDD_TRUE && ev < e->fn->nval && e->fn->val_bdd[ev] != BDD_NONE &&
                        bddImplies(&e->fn->bdd, e->lane_pred, e->fn->val_bdd[ev]));
      char ebuf[64];
      e2FmtVal(e, ev, ebuf);
      int tid = ++e->temp_id;
      if (in->type != V2_T_VOID) textAdd(e->out, "uint _ga%d = 0u;\n", tid);
      if (!exec_known) textAdd(e->out, "if (%s) {\n", ebuf);
      else textAdd(e->out, "{\n");
      if (has_saddr) textAdd(e->out, "  ulong _gt = %s + ulong(%s) + ulong(long(%d));\n", a[0], a[1], off);
      else textAdd(e->out, "  ulong _gt = %s + ulong(long(%d));\n", a[0], off);
      textAdd(e->out, "  ulong _ap = g_host_w(_gt & ~3ul, WINDOW); if (_ap) { uint _ar = ");
      e2EmitAtomicExpr(e, rest + 7, "_ap", a[2], is_cas ? a[3] : "0u");
      if (in->type != V2_T_VOID) textAdd(e->out, "; _ga%d = _ar; }\n", tid);
      else textAdd(e->out, "; (void)_ar; }\n");
      textAdd(e->out, "}\n");
      if (in->type != V2_T_VOID) { e2EmitLhs(e, in); textAdd(e->out, "_ga%d;\n", tid); }
      break;
    }
    case V2_OP_LDS_OP: {
      const Op *op = &e->c->op[in->aux0];
      const Inst *inst = &op->i;
      const char *nm = inst->row->name;
      if (in->aux1 == 1u) {
        // ds_swizzle_b32
        if (e->c->p->stage == GPU_VERTEX) { e2Fail(e, "unmatched vertex ds_swizzle"); break; }
        unsigned o = instField(inst, 0, 16);
        int can_quad = (e->c->p->stage == GPU_COMPUTE || e->c->p->stage == GPU_MESH || e->c->p->stage == GPU_PIXEL);
        int can_simd = (e->c->p->stage == GPU_COMPUTE || e->c->p->stage == GPU_MESH || (e->c->p->stage == GPU_PIXEL && e->fn->pixel_simd));
        char mv[128];
        snprintf(mv, sizeof mv, "select(0u, %s, %s)", a[0], a[1]);
        e2EmitLhs(e, in);
        if (o >= 0xc000u) {
          textAdd(e->out, "LANES(%s, ushort(((LANE & ~31u) | (((LANE & %uu) | ((LANE %c %uu) & %uu)) & 31u)) & 31u));\n",
                  mv, o & 31u, ((o >> 10) & 1u) ? '-' : '+', (o >> 5) & 31u, 31u & ~(o & 31u));
        } else if (o & 0x8000u) {
          unsigned q = o & 0xffu;
          if (can_quad && (q == 0x00u || q == 0x55u || q == 0xaau || q == 0xffu))
            textAdd(e->out, "quad_broadcast(%s, %uu);\n", mv, q & 3u);
          else if (can_quad && (q == 0xb1u || q == 0x4eu || q == 0x1bu))
            textAdd(e->out, "quad_shuffle_xor(%s, %uu);\n", mv, q == 0xb1u ? 1u : q == 0x4eu ? 2u : 3u);
          else if (can_quad)
            textAdd(e->out, "quad_shuffle(%s, ushort((0x%xu >> ((LANE & 3u) * 2u)) & 3u));\n", mv, q);
          else
            textAdd(e->out, "LANES(%s, ushort(((LANE & ~3u) | ((0x%xu >> ((LANE & 3u) * 2u)) & 3u)) & 31u));\n", mv, q);
        } else {
          unsigned am = o & 31u, om = (o >> 5) & 31u, xm = (o >> 10) & 31u;
          if (can_simd && am == 31u && om == 0u) textAdd(e->out, "simd_shuffle_xor(%s, ushort(%uu));\n", mv, xm);
          else if (can_simd && am == 0u) textAdd(e->out, "simd_broadcast(%s, ushort(%uu));\n", mv, om ^ xm);
          else textAdd(e->out, "LANES(%s, ushort(((((LANE & %uu) | %uu) ^ %uu)) & 31u));\n", mv, am, om, xm);
        }
        break;
      }
      if (in->aux1 == 2u) {
        // ds_bpermute_b32
        unsigned o = instField(inst, 0, 16);
        e2EmitLhs(e, in);
        if (o) textAdd(e->out, "LANES(select(0u, %s, %s), ushort(((%s + %uu) >> 2) & 31u));\n", a[1], a[2], a[0], o);
        else textAdd(e->out, "LANES(select(0u, %s, %s), ushort((%s >> 2) & 31u));\n", a[1], a[2], a[0]);
        break;
      }
      // Compute LDS ops (read / write / atomic)
      unsigned o0 = instField(inst, 0, 8), o1 = instField(inst, 8, 8), off = instField(inst, 0, 16);
      const char *rest = nm + 3;
      int pair = !strncmp(rest, "read2", 5) || !strncmp(rest, "write2", 6);
      int st64 = (strstr(rest, "st64") != NULL);
      int wide = (strlen(rest) >= 2 && !strcmp(rest + strlen(rest) - 2, "64"));
      unsigned unit = (wide ? 8u : 4u) * (st64 ? 64u : 1u), w = wide ? 2u : 1u;
      V2Val ev = e->fn->args[in->arg_off + in->nargs - 1u];
      int exec_known = (e->lane_pred != BDD_TRUE && ev < e->fn->nval && e->fn->val_bdd[ev] != BDD_NONE &&
                        bddImplies(&e->fn->bdd, e->lane_pred, e->fn->val_bdd[ev]));
      char ebuf[64];
      e2FmtVal(e, ev, ebuf);
      if (!strncmp(rest, "read", 4)) {
        unsigned nres = (in->aux1 >> 12) & 0xfu;
        textAdd(e->out, "uint4 _lr%u = uint4(0u);\n", in->dst);
        if (!exec_known) textAdd(e->out, "if (%s) {\n", ebuf);
        else textAdd(e->out, "{\n");
        if (strstr(rest, "_d16") && in->nargs == 3u) {
          // read_{u8,i8,u16}_d16[_hi]: the 16-bit value into one half of dst's old value (a[1]); the other half kept
          int b16 = rest[6] == '1', hi = strstr(rest, "_hi") != NULL;
          const char *v = b16 ? "(_x & 0xffffu)" : rest[5] == 'i' ? "(uint(int(_x << 24) >> 24) & 0xffffu)" : "(_x & 0xffu)";
          textAdd(e->out, "  uint _t = %s + %uu, _x = LDS_R(_t) >> ((_t & %uu) * 8u); _lr%u.x = ", a[0], off, b16 ? 2u : 3u, in->dst);
          if (hi) textAdd(e->out, "(%s & 0xffffu) | (%s << 16);\n", a[1], v);
          else textAdd(e->out, "(%s & 0xffff0000u) | %s;\n", a[1], v);
        } else if (!strcmp(rest, "read_u16") || !strcmp(rest, "read_i16")) {
          textAdd(e->out, "  uint _t = %s + %uu, _x = LDS_R(_t) >> ((_t & 2u) * 8u); _lr%u.x = %s;\n",
                  a[0], off, in->dst, rest[5] == 'u' ? "(_x & 0xffffu)" : "uint(int(_x << 16) >> 16)");
        } else if (!strcmp(rest, "read_u8") || !strcmp(rest, "read_i8")) {
          textAdd(e->out, "  uint _t = %s + %uu, _x = LDS_R(_t) >> ((_t & 3u) * 8u); _lr%u.x = %s;\n",
                  a[0], off, in->dst, rest[5] == 'u' ? "(_x & 0xffu)" : "uint(int(_x << 24) >> 24)");
        } else if (!pair && wide) {
          textAdd(e->out, "  _lr%u.xy = LDS_R2(%s + %uu);\n", in->dst, a[0], off);
        } else if (pair && !wide && !st64 && o1 == o0 + 1u) {
          textAdd(e->out, "  _lr%u.xy = LDS_R2(%s + %uu);\n", in->dst, a[0], o0 * 4u);
        } else if (pair && !wide && !st64 && o0 == o1 + 1u) {
          textAdd(e->out, "  uint2 _lp = LDS_R2(%s + %uu); _lr%u.x = _lp.y; _lr%u.y = _lp.x;\n", a[0], o1 * 4u, in->dst, in->dst);
        } else if (pair && wide) {
          textAdd(e->out, "  _lr%u.xy = LDS_R2(%s + %uu); _lr%u.zw = LDS_R2(%s + %uu);\n", in->dst, a[0], o0 * unit, in->dst, a[0], o1 * unit);
        } else {
          for (unsigned p = 0; p < (pair ? 2u : 1u); p++)
            for (unsigned k = 0; k < w; k++)
              textAdd(e->out, "  _lr%u[%u] = LDS_R(%s + %uu);\n", in->dst, p * w + k, a[0], (pair ? (p ? o1 : o0) * unit : off) + 4u * k);
        }
        textAdd(e->out, "}\n");
        e2EmitLhs(e, in); textAdd(e->out, "_lr%u.x;", in->dst);
        if (e->share_mr) {
          for (unsigned k = 1u; k < nres; k++) textAdd(e->out, " _tmr%u = _lr%u.%c;", k, in->dst, "xyzw"[k]);
          textAdd(e->out, "\n");
        } else {
          textAdd(e->out, "\n");
          for (unsigned k = 1u; k < nres; k++) textAdd(e->out, "const uint _mr%u_%u = _lr%u.%c;\n", in->dst, k, in->dst, "xyzw"[k]);
        }
      } else if (!strncmp(rest, "write", 5)) {
        if (!exec_known) textAdd(e->out, "if (%s) {\n", ebuf);
        else textAdd(e->out, "{\n");
        if (!strcmp(rest, "write_b16") || !strcmp(rest, "write_b8") || !strcmp(rest, "write_b16_d16_hi") || !strcmp(rest, "write_b8_d16_hi")) {
          unsigned m = (rest[7] == '1') ? 0xffffu : 0xffu, s = (rest[7] == '1') ? 2u : 3u;
          const char *hs = strstr(rest, "_d16_hi") ? " >> 16" : "";   // _d16_hi: the data's high half, same address
          textAdd(e->out, "  uint _t = %s + %uu, _s = (_t & %uu) * 8u; if ((_t >> 2) < LDS_N) LDS_SUB(_t >> 2, 0x%xu << _s, ((%s%s) & 0x%xu) << _s);\n",
                  a[0], off, s, m, a[1], hs, m);
        } else if (!pair && wide) {
          textAdd(e->out, "  LDS_W2(%s + %uu, %s, %s);\n", a[0], off, a[1], a[2]);
        } else if (pair && !wide && !st64 && o1 == o0 + 1u) {
          textAdd(e->out, "  LDS_W2(%s + %uu, %s, %s);\n", a[0], o0 * 4u, a[1], a[2]);
        } else if (pair && wide) {
          textAdd(e->out, "  LDS_W2(%s + %uu, %s, %s); LDS_W2(%s + %uu, %s, %s);\n", a[0], o0 * unit, a[1], a[2], a[0], o1 * unit, a[3], a[4]);
        } else {
          unsigned ai = 1u;
          for (unsigned p = 0; p < (pair ? 2u : 1u); p++)
            for (unsigned k = 0; k < w; k++)
              textAdd(e->out, "  LDS_W(%s + %uu, %s);\n", a[0], (pair ? (p ? o1 : o0) * unit : off) + 4u * k, a[ai++]);
        }
        textAdd(e->out, "}\n");
      } else {
        int tid = ++e->temp_id;
        if (in->type != V2_T_VOID) textAdd(e->out, "uint _la%d = 0u;\n", tid);
        if (!exec_known) textAdd(e->out, "if (%s) {\n", ebuf);
        else textAdd(e->out, "{\n");
        if (!strcmp(rest, "cmpst_rtn_b32") || !strcmp(rest, "cmpst_b32")) {
          textAdd(e->out, "  uint _t = (%s + %uu) >> 2, _old = %s; if (_t < LDS_N) { while (!atomic_compare_exchange_weak_explicit(&lds_[_t], &_old, %s, memory_order_relaxed, memory_order_relaxed) && _old == %s) {} } else _old = 0u;\n",
                  a[0], off, a[1], a[2], a[1]);
          if (in->type != V2_T_VOID) textAdd(e->out, "  _la%d = _old;\n", tid);
        } else if (!strcmp(rest, "wrxchg_rtn_b32")) {
          textAdd(e->out, "  uint _t = (%s + %uu) >> 2; if (_t < LDS_N) _la%d = atomic_exchange_explicit(&lds_[_t], %s, memory_order_relaxed);\n",
                  a[0], off, tid, a[1]);
        } else {
          static const struct { const char *n, *f; int sign; } kLA[18] = {
            {"add_u32","add",0},{"sub_u32","sub",0},{"min_i32","min",1},{"max_i32","max",1},{"min_u32","min",0},{"max_u32","max",0},
            {"and_b32","and",0},{"or_b32","or",0},{"xor_b32","xor",0},
            {"add_rtn_u32","add",0},{"sub_rtn_u32","sub",0},{"min_rtn_i32","min",1},{"max_rtn_i32","max",1},{"min_rtn_u32","min",0},{"max_rtn_u32","max",0},
            {"and_rtn_b32","and",0},{"or_rtn_b32","or",0},{"xor_rtn_b32","xor",0}
          };
          int lk = -1;
          for (int k = 0; k < 18; k++) if (!strcmp(kLA[k].n, rest)) { lk = k; break; }
          if (lk < 0) { e2Fail(e, "lds op %s", nm); }
          else {
            textAdd(e->out, "  uint _t = (%s + %uu) >> 2; if (_t < LDS_N) { uint _old = uint(atomic_fetch_%s_explicit(%s&lds_[_t], %s%s%s, memory_order_relaxed)); ",
                    a[0], off, kLA[lk].f, kLA[lk].sign ? "(threadgroup atomic_int *)" : "",
                    kLA[lk].sign ? "int(" : "", a[1], kLA[lk].sign ? ")" : "");
            if (in->type != V2_T_VOID) textAdd(e->out, "_la%d = _old; }\n", tid);
            else textAdd(e->out, "(void)_old; }\n");
          }
        }
        textAdd(e->out, "}\n");
        if (in->type != V2_T_VOID) { e2EmitLhs(e, in); textAdd(e->out, "_la%d;\n", tid); }
      }
      break;
    }
    case V2_OP_RESOLVE_VIEW: {
      uint32_t vs = e2NbSlot(e, in->dst);
      e2EmitLhs(e, in);
      if (vs != UINT32_MAX) {
        textAdd(e->out, "ns_[%u].generation;\n", vs);
      } else {
        textAdd(e->out, "%s(uint4(%s, %s, %s, %s), uint4(%s, %s, %s, %s), env, true);\n",
                in->uni >= V2_UNI_SIMD32 ? "v2_view_fast_u" : "v2_view_fast_d",
                a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7]);
        if (e2ViewOnce(e, in->dst, 2u)) { char row[64]; e2FmtVal(e, in->dst, row); textAdd(e->out, "_vh%u = %s != 0u ? VIEWS_U[%s].read : 0ul;\n", in->dst, row, row); }
      }
      break;
    }
    case V2_OP_RESOLVE_SAMP: {
      char cs_dummy[360];
      float sb_dummy = 0.0f;
      if (e2TryConstSampler(e->fn, in->dst, (int)in->aux0, cs_dummy, &sb_dummy)) {
        // Compile-time constant raw RDNA2 S# -> emitted directly as constexpr sampler at use sites!
        break;
      }
      uint32_t ss = e2NbSlot(e, in->dst);
      e2EmitLhs(e, in);
      if (ss != UINT32_MAX) {
        textAdd(e->out, "ns_[%u].generation;\n", ss);
      } else {
        textAdd(e->out, "v2_samp_fast(uint4(%s, %s, %s, %s), env, true, %s);\n",
                a[0], a[1], a[2], a[3], in->aux0 ? "true" : "false");
      }
      break;
    }
    case V2_OP_IMG_OP:
      e2EmitImg(e, in);
      break;
    case V2_OP_BVH_INTERSECT: {
      int is64 = (in->aux0 & 1u) != 0u;
      unsigned dmask = (in->aux0 >> 8) & 0xfu;
      unsigned nch = in->aux1;
      unsigned b = is64 ? 4u : 3u;
      V2Val ev = e->fn->args[in->arg_off + in->nargs - 1u];
      int exec_known = (e->lane_pred != BDD_TRUE && ev < e->fn->nval && e->fn->val_bdd[ev] != BDD_NONE &&
                        bddImplies(&e->fn->bdd, e->lane_pred, e->fn->val_bdd[ev]));
      char ebuf[64];
      e2FmtVal(e, ev, ebuf);
      char np[160];
      if (is64) snprintf(np, sizeof np, "(ulong(%s) | (ulong(%s) << 32))", a[2], a[3]);
      else snprintf(np, sizeof np, "ulong(%s)", a[2]);
      char base_e[160];
      snprintf(base_e, sizeof base_e, "(((ulong(%s & 0xffu) << 32) | ulong(%s)) << 8)", a[1], a[0]);
      char sort_e[80];
      snprintf(sort_e, sizeof sort_e, "((%s >> 31) != 0u)", a[1]);
      if (e->share_mr) {
        if (!exec_known) textAdd(e->out, "_tbr = uint4(0u); if (%s) {\n", ebuf);
        textAdd(e->out, "_tbr = g_bvh_intersect(%s, %s, %s, _gF(%s), float3(_gF(%s), _gF(%s), _gF(%s)), float3(_gF(%s), _gF(%s), _gF(%s)), float3(_gF(%s), _gF(%s), _gF(%s)), bvh_win_);\n",
                np, base_e, sort_e, a[b], a[b+1], a[b+2], a[b+3], a[b+4], a[b+5], a[b+6], a[b+7], a[b+8], a[b+9]);
        if (!exec_known) textAdd(e->out, "}\n");
        if (nch > 0u) {
          unsigned out_k = 0u;
          for (unsigned ch = 0; ch < 4u; ch++) {
            if (!((dmask >> ch) & 1u)) continue;
            if (out_k == 0u) { e2EmitLhs(e, in); textAdd(e->out, "_tbr.%c;", "xyzw"[ch]); }
            else textAdd(e->out, " _tmr%u = _tbr.%c;", out_k, "xyzw"[ch]);
            out_k++;
          }
          textAdd(e->out, "\n");
        }
      } else {
        int tid = ++e->temp_id;
        textAdd(e->out, "uint4 _bv%d = uint4(0u);\n", tid);
        if (!exec_known) textAdd(e->out, "if (%s) {\n", ebuf);
        textAdd(e->out, "_bv%d = g_bvh_intersect(%s, %s, %s, _gF(%s), float3(_gF(%s), _gF(%s), _gF(%s)), float3(_gF(%s), _gF(%s), _gF(%s)), float3(_gF(%s), _gF(%s), _gF(%s)), bvh_win_);\n",
                tid, np, base_e, sort_e, a[b], a[b+1], a[b+2], a[b+3], a[b+4], a[b+5], a[b+6], a[b+7], a[b+8], a[b+9]);
        if (!exec_known) textAdd(e->out, "}\n");
        if (nch > 0u) {
          unsigned out_k = 0u;
          for (unsigned ch = 0; ch < 4u; ch++) {
            if (!((dmask >> ch) & 1u)) continue;
            if (out_k == 0u) { e2EmitLhs(e, in); textAdd(e->out, "_bv%d.%c;\n", tid, "xyzw"[ch]); }
            else textAdd(e->out, "const uint _mr%u_%u = _bv%d.%c;\n", in->dst, out_k, tid, "xyzw"[ch]);
            out_k++;
          }
        }
      }
      break;
    }
    case V2_OP_INTERP: {
      if (in->aux1 & V2_INTERP_P1_TOKEN) { e2Fail(e, "interp_f16 p1 token"); break; }   // build2 removes every token
      unsigned attr = in->aux0, chan = in->aux1 & 3u, half = (in->aux1 >> 6) & 3u;
      unsigned hi_dst = (in->aux1 >> 8) & 1u, rtz = (in->aux1 >> 9) & 1u;
      e2EmitLhs(e, in);
      if (!half && in->nargs == 1)
        textAdd(e->out, "as_type<uint>(fma(as_type<float>(%s),ip%u_%u.y,ip%u_%u.x));\n", a[0], attr, chan, attr, chan);
      else if (!half && in->nargs == 2)
        textAdd(e->out, "as_type<uint>(fma(as_type<float>(%s),ip%u_%u.z,as_type<float>(%s)));\n", a[0], attr, chan, a[1]);
      else if (half == 0u) {
        textAdd(e->out, "as_type<uint>(in_.a%u.%c);\n", attr, "xyzw"[chan]);
      } else {
        const char *hs = (half == 1u) ? "l" : "h";
        char hx[96];
        if (e->c->compactAttrs) snprintf(hx, sizeof hx, "in_.a%u%s.%c", attr, hs, "xyzw"[chan]);
        else if (rtz) snprintf(hx, sizeof hx, "g_rtz(float(in_.a%u%s.%c))", attr, hs, "xyzw"[chan]);
        else snprintf(hx, sizeof hx, "half(in_.a%u%s.%c)", attr, hs, "xyzw"[chan]);
        if (hi_dst) textAdd(e->out, "((%s & 0xffffu) | (uint(as_type<ushort>(%s)) << 16));\n", a[0], hx);
        else textAdd(e->out, "((%s & 0xffff0000u) | uint(as_type<ushort>(%s)));\n", a[0], hx);
      }
      break;
    }
    case V2_OP_VFETCH: {
      const gpuProgram *p = e->c->p;
      unsigned ntot = in->aux0;
      uint64_t live_vf[2] = {0ull, 0ull};
      int prune_vf = (e->c->compactAttrs && ntot <= 128u);
      if (prune_vf) {
        for (uint32_t j = 0; j < e->fn->ninst; j++) {
          const V2Inst *u = &e->fn->insts[j];
          if (u->flags & V2_F_DEAD) continue;
          if (u->kind == V2_OP_RESULT_PART && u->nargs >= 1u && e->fn->args[u->arg_off] == in->dst) {
            if (u->aux0 < 128u) live_vf[u->aux0 >> 6] |= 1ull << (u->aux0 & 63u);
          } else {
            for (uint32_t ka = 0; ka < u->nargs; ka++) {
              if (e->fn->args[u->arg_off + ka] == in->dst) { live_vf[0] |= 1ull; break; }
            }
          }
        }
      }
      int tid = ++e->temp_id;
      textAdd(e->out, "uint _vf%u[%u] = {};\nif (%s) {\n  ulong vbt%d_ = as_type<ulong>(uint2(%s, %s));\n",
              in->dst, ntot ? ntot : 1u, a[2], tid, a[0], a[1]);
      textAdd(e->out, "  if (__builtin_expect(vbt%d_ != 0ul, 1)) {\n    WinBase vwb%d_ = g_winbase(vbt%d_, WINDOW);\n", tid, tid, tid);
      uint32_t loaded_slots = 0u;
      unsigned idx = 0u;
      for (unsigned k = 0; k < p->nvfetch; k++) {
        unsigned row = p->vfetch[k].row, mask = p->vfetch[k].mask & 0xfu, vgpr = p->vfetch[k].vgpr;
        if (!mask) continue;
        unsigned row_live_ch = 0u, row_cnt = 0u;
        for (unsigned ch = 0; ch < 4u; ch++) {
          if (!((mask >> ch) & 1u) || vgpr + ch >= 256u) continue;
          unsigned ci = idx + row_cnt;
          if (!prune_vf || (ci < 128u && ((live_vf[ci >> 6] >> (ci & 63u)) & 1ull))) row_live_ch |= 1u << ch;
          row_cnt++;
        }
        if (!row_live_ch) { idx += row_cnt; continue; }
        unsigned slot = (e->c->hasVfetchMap && row < 32u) ? e->c->vfetchSlot[row] : row;
        unsigned inst_f = (e->c->hasVfetchMap && row < 32u) ? e->c->vfetchInst[row] : 0u;
        unsigned step = (e->c->hasVfetchMap && row < 32u) ? e->c->vfetchStep[row] : 0u;
        if (slot == 0xffu) {
          for (unsigned ch = 0; ch < 4u; ch++)
            if (((mask >> ch) & 1u) && vgpr + ch < 256u) {
              if ((row_live_ch >> ch) & 1u) textAdd(e->out, "    _vf%u[%u] = %s;\n", in->dst, idx, ch == 3u ? "0x3f800000u" : "0u");
              idx++;
            }
          continue;
        }
        char dname[48];
        if (slot < 32u) {
          snprintf(dname, sizeof dname, "vd%d_%u_", tid, slot);
          if (!(loaded_slots & (1u << slot))) {
            loaded_slots |= 1u << slot;
            textAdd(e->out, "    uint4 %s = g_sload4_h(vwb%d_, %uul, WINDOW);\n", dname, tid, slot * 16u);
          }
        } else {
          snprintf(dname, sizeof dname, "vd%d_x%u_", tid, k);
          textAdd(e->out, "    uint4 %s = g_sload4_h(vwb%d_, %uul, WINDOW);\n", dname, tid, slot * 16u);
        }
        char ix[80];
        if (!inst_f) snprintf(ix, sizeof ix, "fetch_v_");
        else if (step == 0u) snprintf(ix, sizeof ix, "(fetch_i_ - instance_)");
        else if (step == 1u) snprintf(ix, sizeof ix, "fetch_i_");
        else snprintf(ix, sizeof ix, "((fetch_i_ - instance_) + instance_ / %uu)", step);
        unsigned want = (row_live_ch & 8u) ? 4u : (row_live_ch & 4u) ? 3u : (row_live_ch & 2u) ? 2u : 1u;
        textAdd(e->out, "    { Buf b_ = g_buf(%s, %s, 0u, 0u, LANE, WINDOW); uint4 r_ = g_fetchD(%s.w >> 12 & 0x7fu, %s.w & 0xfffu, b_, %uu, WINDOW);\n",
                dname, ix, dname, dname, want);
        for (unsigned ch = 0; ch < 4u; ch++)
          if (((mask >> ch) & 1u) && vgpr + ch < 256u) {
            if ((row_live_ch >> ch) & 1u) textAdd(e->out, "      _vf%u[%u] = r_[%u];\n", in->dst, idx, ch);
            idx++;
          }
        textAdd(e->out, "    }\n");
      }
      textAdd(e->out, "  } else {\n");
      idx = 0u;
      for (unsigned k = 0; k < p->nvfetch; k++) {
        unsigned row = p->vfetch[k].row, mask = p->vfetch[k].mask & 0xfu, vgpr = p->vfetch[k].vgpr;
        if (!mask) continue;
        unsigned slot = (e->c->hasVfetchMap && row < 32u) ? e->c->vfetchSlot[row] : row;
        for (unsigned ch = 0; ch < 4u; ch++)
          if (((mask >> ch) & 1u) && vgpr + ch < 256u) {
            if (!prune_vf || (idx < 128u && ((live_vf[idx >> 6] >> (idx & 63u)) & 1ull)))
              textAdd(e->out, "    _vf%u[%u] = %s;\n", in->dst, idx, (slot == 0xffu && ch == 3u) ? "0x3f800000u" : "0u");
            idx++;
          }
      }
      textAdd(e->out, "  }\n}\n");
      e2EmitLhs(e, in);
      textAdd(e->out, "_vf%u[0];\n", in->dst);
      break;
    }
    case V2_OP_SENDMSG:
      textAdd(e->out, "sent_ = true; count_ = (%s & 0x7ffu) ? ((%s >> 12) & 0x7ffu) : 0u;\n", a[0], a[0]);
      break;
    case V2_OP_EXPORT: {
      unsigned tgt = in->aux0 & 0x3fu, en = (in->aux0 >> 8) & 0xfu, compr = (in->aux0 >> 12) & 1u;
      if (e->c->p->stage == GPU_VERTEX) {
        textAdd(e->out, "if (%s) {\n", a[4]);
        if (tgt == 12u) {
          if (en == 0xfu) textAdd(e->out, "  o_.pos = as_type<float4>(uint4(%s, %s, %s, %s));\n", a[0], a[1], a[2], a[3]);
          else for (unsigned k = 0; k < 4u; k++) if ((en >> k) & 1u) textAdd(e->out, "  o_.pos.%c = as_type<float>(%s);\n", "xyzw"[k], a[k]);
        } else if (tgt >= 13u && tgt <= 15u) {
          uint32_t v = e->c->p->clip_control;
          int base = e2VsClipBase(v, tgt - 12u);
          if (base == -2) {
            if ((v & (1u << 18)) && (en & 4u)) textAdd(e->out, "  o_.rt_index = (%s) & 0x7ffu;\n", a[2]);
            if ((v & (1u << 19)) && (en & 4u)) textAdd(e->out, "  o_.vp_index = ((%s) >> 16) & 0xfu;\n", a[2]);
          } else if (base >= 0) {
            for (unsigned k = 0; k < 4u; k++)
              if (((en >> k) & 1u) && ((v >> (base + k)) & 1u)) textAdd(e->out, "  o_.clip[%u] = as_type<float>(%s);\n", (unsigned)base + k, a[k]);
          }
        } else if (tgt >= 32u) {
          unsigned p = tgt - 32u;
          if (en == 0xfu) textAdd(e->out, "  o_.p%u = uint4(%s, %s, %s, %s);\n", p, a[0], a[1], a[2], a[3]);
          else for (unsigned k = 0; k < 4u; k++) if ((en >> k) & 1u) textAdd(e->out, "  o_.p%u.%c = %s;\n", p, "xyzw"[k], a[k]);
        }
        textAdd(e->out, "}\n");
        break;
      }
      if (e->c->p->stage == GPU_MESH) {
        textAdd(e->out, "if (%s) {\n", a[4]);
        if (tgt == 12u) {
          for (unsigned k = 0; k < 4u; k++) if ((en >> k) & 1u) textAdd(e->out, "  o_.pos.%c = as_type<float>(%s);\n", "xyzw"[k], a[k]);
          if (en) textAdd(e->out, "  vertex_ = true;\n");
        } else if (tgt >= 13u && tgt <= 15u) {
          int base = e2MsClipBase(e->c->p->clip_control, tgt - 12u);
          if (base < 0) { e2Fail(e, "mesh clip target %u", tgt); }
          else {
            for (unsigned k = 0; k < 4u; k++)
              if (((en >> k) & 1u) && ((e->c->p->clip_control >> (base + k)) & 1u))
                textAdd(e->out, "  o_.clip[%u] = as_type<float>(%s);\n", (unsigned)base + k, a[k]);
          }
        } else if (tgt == 20u) {
          textAdd(e->out, "  prim_ = %s;\n", a[0]);
        } else if (tgt >= 32u) {
          unsigned p = tgt - 32u;
          for (unsigned k = 0; k < 4u; k++) if ((en >> k) & 1u) textAdd(e->out, "  o_.p%u.%c = %s;\n", p, "xyzw"[k], a[k]);
        }
        textAdd(e->out, "}\n");
        break;
      }
      textAdd(e->out, "if (%s) {\n", a[4]);
      if (tgt < 8u) {
        unsigned f = e->c->p->export_format[tgt];
        if (!compr && en == 0xfu) {
          textAdd(e->out, e2IsUintTgt(e->c, tgt) ? "  o%u_ = uint4(%s, %s, %s, %s);\n"
                        : e2IsSintTgt(e->c, tgt) ? "  o%u_ = as_type<int4>(uint4(%s, %s, %s, %s));\n"
                                                 : "  o%u_ = as_type<float4>(uint4(%s, %s, %s, %s));\n",
                  tgt, a[0], a[1], a[2], a[3]);
        } else {
          for (unsigned k = 0; k < 4u; k++) {
            int on = compr ? ((en >> (k & ~1u)) & 1u) : ((en >> k) & 1u);
            if (!on) continue;
            char x[80];
            if (compr) snprintf(x, sizeof x, (k & 1u) ? "(%s >> 16)" : "(%s & 0xffffu)", a[k >> 1]);
            else snprintf(x, sizeof x, "%s", a[k]);
            if (f == 4u) textAdd(e->out, "  o%u_.%c = float(as_type<half>(ushort(%s)));\n", tgt, "xyzw"[k], x);
            else if (f == 5u) textAdd(e->out, "  o%u_.%c = float(%s) / 65535.0f;\n", tgt, "xyzw"[k], x);
            else if (f == 6u) textAdd(e->out, "  o%u_.%c = max(float(as_type<short>(ushort(%s))) / 32767.0f, -1.0f);\n", tgt, "xyzw"[k], x);
            else if (f == 7u || e2IsUintTgt(e->c, tgt)) textAdd(e->out, "  o%u_.%c = %s;\n", tgt, "xyzw"[k], x);
            else if (f == 8u) textAdd(e->out, "  o%u_.%c = int(as_type<short>(ushort(%s)));\n", tgt, "xyzw"[k], x);
            else if (e2IsSintTgt(e->c, tgt)) textAdd(e->out, "  o%u_.%c = as_type<int>(%s);\n", tgt, "xyzw"[k], x);
            else textAdd(e->out, "  o%u_.%c = as_type<float>(%s);\n", tgt, "xyzw"[k], x);
          }
        }
      } else if (tgt == 8u) {
        if (en & 1u) textAdd(e->out, "  depth_ = as_type<float>(%s);\n", a[0]);
        if (en & 2u) textAdd(e->out, "  stencil_ = (%s >> 16) & 255u;\n", a[1]);
        if (en & 4u) textAdd(e->out, "  coverage_ = %s;\n", a[2]);
      }
      textAdd(e->out, "}\n");
      break;
    }
    case V2_OP_KILL:
      textAdd(e->out, "valid_ = %s;\n", a[0]);
      break;
    case V2_OP_BARRIER: {
      if (in->aux0 & 0x100u) {
        if (e->fn->wave64 && e->c->tg64) textAdd(e->out, "threadgroup_barrier(mem_flags::mem_threadgroup);\n");
        else textAdd(e->out, "simdgroup_barrier(mem_flags::mem_threadgroup);\n");
      } else {
        unsigned threads = e->c->p->group[0] * e->c->p->group[1] * e->c->p->group[2];
        int single_sg = !e->compute_rounds && (!e->fn->wave64 && threads <= 32u);
        uint8_t bf = e->c->hasDivBarrier ? e->c->opBarUnion : (uint8_t)(in->aux0 & 0xffu);
        int m = ((e->compute_rounds || e->fn->uses_lds || e->c->tg64) ? 1 : 0) | ((bf & 1) ? 2 : 0) | ((bf & 2) ? 4 : 0);
        const char *fl = barrierFlagsMask(m);
        if (e->c->p->stage == GPU_MESH) {
          if (e->compute_rounds) textAdd(e->out, "BARRIER\n");
          else if (single_sg) textAdd(e->out, "simdgroup_barrier(BARRIER_FLAGS);\n");
          else textAdd(e->out, "threadgroup_barrier(BARRIER_FLAGS);\n");
        } else if (e->compute_rounds) textAdd(e->out, "BARRIER_M(%s)\n", fl);
        else if (single_sg) textAdd(e->out, "simdgroup_barrier(%s);\n", fl);
        else textAdd(e->out, "threadgroup_barrier(%s);\n", fl);
      }
      break;
    }
    case V2_OP_FENCE: {
      int dev = (in->aux0 & 3u) != 0u;
      int tex = (in->aux0 & 4u) != 0u;
      if (dev && tex) textAdd(e->out, "FENCE\n");
      else if (dev) textAdd(e->out, "FENCE_DEV\n");
      else if (tex) textAdd(e->out, "%s\n", e->c->shared ? "FENCE_TEX" : "FENCE_TEX_TG");
      break;
    }
    default:
      e2Fail(e, "unhandled emit kind %u", in->kind);
      break;
  }
}

static int e2IsTg64Exch(const Emit2 *e, uint32_t iid) {
  const V2Inst *in = &e->fn->insts[iid];
  if (in->flags & V2_F_DEAD) return 0;
  if (in->kind == V2_OP_BALLOT && in->type == V2_T_U64) return 1;
  if (in->kind == V2_OP_READFIRSTLANE || in->kind == V2_OP_READLANE) return 1;
  if (in->kind == V2_OP_ANY && in->aux0 == 0u && !(e->skip_any && e->skip_any[iid])) return 1;
  return 0;
}

static int e2ConstU32Val(const V2Func *fn, V2Val v, uint32_t *out) {
  if (v >= fn->nval) return 0;
  const V2Inst *di = &fn->insts[fn->def_inst[v]];
  if (di->kind == V2_OP_CONST && di->type == V2_T_U32) { *out = (uint32_t)di->imm64; return 1; }
  return 0;
}

// Emit all live instructions of block `bk`:
//  - Fuses Wave64 cross-half reduction pairs `SHUFFLE(x,32) + op(x) + SHUFFLE(res,0)` into 1 barrier!
//  - Coalesces 2..8 consecutive independent mixed tg64 exchanges (ANY/BALLOT64/RFL/READLANE) into 1 barrier!
static void e2EmitBlockInsts(Emit2 *e, const V2Block *bk) {
  const V2Func *fn = e->fn;
  int tg = (e->c->tg64 != 0);
  uint32_t bank = e->tg64_bank ? e->tg64_bank : 10u;
  for (uint32_t k = 0; k < bk->ninst && !e->err; k++) {
    uint32_t iid = bk->insts[k];
    const V2Inst *in = &fn->insts[iid];
    if (in->flags & V2_F_DEAD) continue;
    if (e->lip_hz && (in->flags & V2_F_SIDE_FX)) textAdd(e->out, "/*R61HZ*/");

    // Pattern 1: Wave64 cross-half reduction pair `SHUFFLE(x, 32) + commut_op(x) + SHUFFLE(sum, 0)` -> 1 barrier!
    if (tg && in->kind == V2_OP_READLANE && in->nargs == 2u && in->dst < fn->nval && fn->use_cnt[in->dst] == 1u) {
      uint32_t l0 = 0u;
      if (e2ConstU32Val(fn, fn->args[in->arg_off + 1u], &l0) && ((l0 & 63u) == 32u || (l0 & 63u) == 0u)) {
        uint32_t j1 = k + 1u;
        while (j1 < bk->ninst && ((fn->insts[bk->insts[j1]].flags & V2_F_DEAD) || fn->insts[bk->insts[j1]].kind == V2_OP_CONST)) j1++;
        uint32_t j2 = j1 + 1u;
        while (j2 < bk->ninst && ((fn->insts[bk->insts[j2]].flags & V2_F_DEAD) || fn->insts[bk->insts[j2]].kind == V2_OP_CONST)) j2++;
        if (j1 < bk->ninst && j2 < bk->ninst) {
          const V2Inst *op1 = &fn->insts[bk->insts[j1]];
          const V2Inst *sh2 = &fn->insts[bk->insts[j2]];
          uint32_t l2 = 0u;
          if (op1->kind == V2_OP_VALU && op1->nargs == 2u && op1->aux0 < (uint32_t)V2_NVECTOR_ROWS &&
              op1->aux1 == 0u && !(op1->flags & (V2_F_CLAMP | V2_F_OMOD_MASK)) && !((op1->imm64 >> 12) & 1u) &&
              op1->dst < fn->nval && fn->use_cnt[op1->dst] == 1u &&
              sh2->kind == V2_OP_READLANE && sh2->nargs == 2u && fn->args[sh2->arg_off] == op1->dst &&
              e2ConstU32Val(fn, fn->args[sh2->arg_off + 1u], &l2) && ((l2 & 63u) == ((l0 & 63u) ^ 32u))) {
            V2Val x = fn->args[in->arg_off];
            V2Val a0 = fn->args[op1->arg_off], a1 = fn->args[op1->arg_off + 1u];
            if ((a0 == in->dst && a1 == x) || (a1 == in->dst && a0 == x)) {
              const char *vnm = v2VectorRows[op1->aux0].name;
              const char *cexpr = !strcmp(vnm, "v_add_nc_u32") ? "(%s + %s)" :
                                  !strcmp(vnm, "v_or_b32")     ? "(%s | %s)" :
                                  !strcmp(vnm, "v_and_b32")    ? "(%s & %s)" :
                                  !strcmp(vnm, "v_xor_b32")    ? "(%s ^ %s)" :
                                  !strcmp(vnm, "v_min_u32")    ? "min(%s, %s)" :
                                  !strcmp(vnm, "v_max_u32")    ? "max(%s, %s)" :
                                  !strcmp(vnm, "v_min_i32")    ? "uint(min(as_type<int>(%s), as_type<int>(%s)))" :
                                  !strcmp(vnm, "v_max_i32")    ? "uint(max(as_type<int>(%s), as_type<int>(%s)))" : NULL;
              if (cexpr) {
                char xb[64]; e2FmtVal(e, x, xb);
                int tid = ++e->temp_id;
                textAdd(e->out, "const uint _rs%d = simd_shuffle(%s, 0u); const uint _rb%d = xp_ * XCHG_BANK; xp_ ^= 1u; if (simd_ == 0u) xchg_[_rb%d + sg_] = _rs%d; threadgroup_barrier(mem_flags::mem_threadgroup);\n",
                        tid, xb, tid, tid, tid);
                char r0[48], r1[48];
                snprintf(r0, sizeof r0, "xchg_[_rb%d]", tid);
                snprintf(r1, sizeof r1, "xchg_[_rb%d + 1u]", tid);
                e2EmitLhs(e, sh2);
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wformat-nonliteral"
#pragma clang diagnostic ignored "-Wformat-security"
                textAdd(e->out, cexpr, r0, r1);
#pragma clang diagnostic pop
                textAdd(e->out, ";\n");
                k = j2;
                continue;
              }
            }
          }
        }
      }
    }

    // Pattern 2: General mixed tg64 exchange batching (ANY / BALLOT64 / RFL / READLANE) -> ONE barrier!
    if (tg && e2IsTg64Exch(e, iid)) {
      const V2Inst *batch[12];
      uint32_t last_k = k;
      uint32_t nb = 0u;
      // Track unique mask ballots (for RFL/BALLOT64 sharing!) and total uint slots in one xchg_ bank
      V2Val masks[12];
      uint32_t mask_off[12];
      uint32_t nmask = 0u;
      uint32_t op_off[12], op_mi[12], op_rfl_true[12];
      uint32_t used_u = 0u;

      for (uint32_t j = k; j < bk->ninst && nb < 12u; j++) {
        uint32_t jid = bk->insts[j];
        const V2Inst *nx = &fn->insts[jid];
        if (nx->flags & V2_F_DEAD) continue;
        if (nx->kind == V2_OP_CONST) continue;
        if (!e2IsTg64Exch(e, jid)) break;
        // Check SSA independence from earlier ops in this batch
        int dep = 0;
        for (uint32_t a = 0; a < nx->nargs && !dep; a++) {
          V2Val av = fn->args[nx->arg_off + a];
          for (uint32_t b = 0; b < nb; b++) if (av == batch[b]->dst) { dep = 1; break; }
        }
        if (dep) break;
        // Compute xchg_ slot requirement for `nx`
        uint32_t need_u = 2u;
        uint32_t mi = UINT32_MAX;
        uint32_t rt = 0u;
        if (nx->kind == V2_OP_READFIRSTLANE && nx->nargs >= 2u) {
          V2Val mv = fn->args[nx->arg_off + 1u];
          if (mv < fn->nval && fn->val_bdd[mv] == BDD_TRUE) {
            rt = 1u; // RFL with mask==TRUE is READLANE(v, 0) -> only 2 uints!
          } else {
            for (uint32_t m = 0; m < nmask; m++) if (masks[m] == mv) { mi = m; break; }
            if (mi == UINT32_MAX) need_u += 2u; // +2 uints for shared mask ballot
          }
        } else if (nx->kind == V2_OP_BALLOT && nx->nargs >= 1u) {
          V2Val mv = fn->args[nx->arg_off];
          for (uint32_t m = 0; m < nmask; m++) if (masks[m] == mv) { mi = m; break; }
          if (mi != UINT32_MAX) need_u = 0u; // reuses existing mask ballot slot!
        }
        if (used_u + need_u > bank) break;
        if (nx->kind == V2_OP_READFIRSTLANE && !rt) {
          V2Val mv = fn->args[nx->arg_off + 1u];
          if (mi == UINT32_MAX) {
            mi = nmask++;
            masks[mi] = mv;
            mask_off[mi] = used_u;
            used_u += 2u;
          }
          op_off[nb] = used_u;
          used_u += 2u;
        } else if (nx->kind == V2_OP_BALLOT) {
          V2Val mv = fn->args[nx->arg_off];
          if (mi == UINT32_MAX) {
            mi = nmask++;
            masks[mi] = mv;
            mask_off[mi] = used_u;
            used_u += 2u;
          }
          op_off[nb] = mask_off[mi];
        } else {
          op_off[nb] = used_u;
          used_u += 2u;
        }
        op_mi[nb] = mi;
        op_rfl_true[nb] = rt;
        batch[nb++] = nx;
        last_k = j;
      }

      if (nb >= 2u) {
        int tid = ++e->temp_id;
        // Phase 1: Compute per-mask SIMD32 ballots & first active lanes
        for (uint32_t m = 0; m < nmask; m++) {
          char mb[64]; e2FmtVal(e, masks[m], mb);
          textAdd(e->out, "const uint _xm%d_%u = uint(ulong(simd_ballot(%s))); const ushort _xf%d_%u = ushort(_xm%d_%u ? ctz(_xm%d_%u) : 0u);\n",
                  tid, m, mb, tid, m, tid, m, tid, m);
        }
        // Phase 2: Compute each op's SIMD32 half value (all lanes participate before barrier!)
        for (uint32_t b = 0; b < nb; b++) {
          const V2Inst *bi = batch[b];
          if (bi->kind == V2_OP_ANY) {
            char mb[64]; e2FmtVal(e, fn->args[bi->arg_off], mb);
            textAdd(e->out, "const uint _xv%d_%u = uint(simd_any(%s));\n", tid, b, mb);
          } else if (bi->kind == V2_OP_READFIRSTLANE) {
            char vb[64]; e2FmtVal(e, fn->args[bi->arg_off], vb);
            if (op_rfl_true[b]) textAdd(e->out, "const uint _xv%d_%u = simd_shuffle(%s, 0u);\n", tid, b, vb);
            else textAdd(e->out, "const uint _xv%d_%u = simd_shuffle(%s, _xf%d_%u);\n", tid, b, vb, tid, op_mi[b]);
          } else if (bi->kind == V2_OP_READLANE) {
            char vb[64], lb[64];
            e2FmtVal(e, fn->args[bi->arg_off], vb);
            e2FmtVal(e, fn->args[bi->arg_off + 1u], lb);
            textAdd(e->out, "const uint _xl%d_%u = (%s & 63u); const uint _xv%d_%u = simd_shuffle(%s, ushort(_xl%d_%u & 31u));\n",
                    tid, b, lb, tid, b, vb, tid, b);
          }
        }
        // Phase 3: Write all half results into disjoint slots of one xchg_ bank + ONE single barrier!
        textAdd(e->out, "const uint _xb%d = xp_ * XCHG_BANK; xp_ ^= 1u;\nif (simd_ == 0u) {", tid);
        for (uint32_t m = 0; m < nmask; m++)
          textAdd(e->out, " xchg_[_xb%d + %uu + sg_] = _xm%d_%u;", tid, mask_off[m], tid, m);
        for (uint32_t b = 0; b < nb; b++) {
          if (batch[b]->kind == V2_OP_BALLOT) continue;
          textAdd(e->out, " xchg_[_xb%d + %uu + sg_] = _xv%d_%u;", tid, op_off[b], tid, b);
        }
        textAdd(e->out, " }\nthreadgroup_barrier(mem_flags::mem_threadgroup);\n");
        // Phase 4: Read Wave64 results at block scope (preserving non-hoisted const SSA declarations!)
        for (uint32_t b = 0; b < nb; b++) {
          const V2Inst *bi = batch[b];
          e2EmitLhs(e, bi);
          if (bi->kind == V2_OP_ANY) {
            textAdd(e->out, "(xchg_[_xb%d + %uu] | xchg_[_xb%d + %uu]) != 0u;\n", tid, op_off[b], tid, op_off[b] + 1u);
          } else if (bi->kind == V2_OP_BALLOT) {
            textAdd(e->out, "as_type<ulong>(uint2(xchg_[_xb%d + %uu], xchg_[_xb%d + %uu]));\n", tid, op_off[b], tid, op_off[b] + 1u);
          } else if (bi->kind == V2_OP_READFIRSTLANE) {
            if (op_rfl_true[b]) {
              textAdd(e->out, "xchg_[_xb%d + %uu];\n", tid, op_off[b]);
            } else {
              uint32_t mo = mask_off[op_mi[b]];
              textAdd(e->out, "xchg_[_xb%d + %uu + ((xchg_[_xb%d + %uu] == 0u && xchg_[_xb%d + %uu] != 0u) ? 1u : 0u)];\n",
                      tid, op_off[b], tid, mo, tid, mo + 1u);
            }
          } else {
            textAdd(e->out, "xchg_[_xb%d + %uu + ((_xl%d_%u >> 5) & 1u)];\n", tid, op_off[b], tid, b);
          }
        }
        k = last_k;
        continue;
      }
    }
    // Pattern 3: Consecutive read-only image ops sharing (bkind, dim, view, samp, eff_exec) -> ONE guard + ONE texture binding!
    // Look past V2_OP_CONST and V2_OP_RESULT_PART belonging to already-collected batch ops (multi-channel taps!).
    if (in->kind == V2_OP_IMG_OP) {
      E2ImgKey k0;
      if (e2ClassifyImgBatch(e, in, &k0)) {
        const V2Inst *ibatch[8];
        const V2Inst *iparts[24];
        uint32_t ip_idx[24];
        uint32_t nb = 0u, nip = 0u, last_k = k;
        ibatch[nb++] = in;
        for (uint32_t j = k + 1u; j < bk->ninst && nb < 8u; j++) {
          const V2Inst *nx = &fn->insts[bk->insts[j]];
          if (nx->flags & V2_F_DEAD) continue;
          if (nx->kind == V2_OP_CONST) continue;
          if (nx->kind == V2_OP_RESULT_PART && nx->nargs == 1u) {
            V2Val bv = fn->args[nx->arg_off];
            int from_batch = 0;
            for (uint32_t b = 0; b < nb; b++) if (bv == ibatch[b]->dst) { from_batch = 1; break; }
            if (from_batch && nip < 24u) {
              iparts[nip] = nx;
              ip_idx[nip] = j;
              nip++;
              continue;
            }
            break;
          }
          E2ImgKey kj;
          if (!e2ClassifyImgBatch(e, nx, &kj)) break;
          if (kj.bkind != k0.bkind || kj.dim != k0.dim || kj.view_v != k0.view_v ||
              kj.samp_v != k0.samp_v || kj.exec_v != k0.exec_v) break;
          // Ensure nx does not read any earlier batch op's dst or extracted part
          int dep = 0;
          for (uint32_t a = 0; a < nx->nargs && !dep; a++) {
            V2Val av = fn->args[nx->arg_off + a];
            for (uint32_t b = 0; b < nb; b++) if (av == ibatch[b]->dst) { dep = 1; break; }
            for (uint32_t p = 0; p < nip && !dep; p++) if (av == iparts[p]->dst) { dep = 1; break; }
          }
          if (dep) break;
          ibatch[nb++] = nx;
          last_k = j;
        }
        if (nb >= 2u) {
          e2EmitImgBatch(e, ibatch, nb, &k0);
          for (uint32_t p = 0; p < nip; p++) if (ip_idx[p] < last_k) e2EmitInst(e, iparts[p]);
          k = last_k;
          continue;
        }
      }
    }
    e2EmitInst(e, in);
  }
}

// Parallel-copy sequentialization along CFG edge (from_blk -> to_blk) using Rideau/Serpette/Leroy:
// Skips coalesced self-copies, emits ready copies directly, and uses ONE shared function-top temp per type
// (_tpu/_tpb/_tpq/_tpcc/_tpcd) to break cycles — ZERO per-edge _pc* allocas!
static void e2EmitPhiCopies(Emit2 *e, uint32_t from_blk, uint32_t to_blk) {
  const V2Block *tb = &e->fn->blocks[to_blk];
  if (tb->nphi == 0u) return;
  typedef struct { unsigned cls; char dn[64], rn[64]; uint8_t done; } PhiCp;
  PhiCp stack_cp[64];
  PhiCp *cps = tb->nphi <= 64u ? stack_cp : (PhiCp *)malloc((size_t)tb->nphi * sizeof *cps);
  if (!cps) return;
  uint32_t ncp = 0u;
  for (uint32_t k = 0; k < tb->nphi; k++) {
    const V2Inst *in = &e->fn->insts[tb->phis[k]];
    if (in->flags & V2_F_DEAD) continue;
    V2Val rhs = V2_VAL_NONE;
    for (uint32_t a = 0; a < in->nargs; a++) {
      if (e->fn->phi_blks[in->arg_off + a] == from_blk) { rhs = e->fn->args[in->arg_off + a]; break; }
    }
    if (rhs == V2_VAL_NONE || rhs == in->dst) continue;
    PhiCp *cp = &cps[ncp];
    cp->cls = e2SlotClass(in);
    cp->done = 0u;
    e2FmtVal(e, in->dst, cp->dn);
    e2FmtVal(e, rhs, cp->rn);
    if (!strcmp(cp->dn, cp->rn)) continue;
    ncp++;
  }
  if (ncp == 0u) { if (cps != stack_cp) free(cps); return; }

  static const char *const kTmp[7] = { "_tpu", "_tpb", "_tpq", "_tpcc", "_tpcd", "_tpwb", "_tpbd" };
  uint32_t rem = ncp;
  while (rem > 0u) {
    int progress = 0;
    for (uint32_t i = 0; i < ncp; i++) {
      if (cps[i].done) continue;
      // Ready iff no other remaining copy reads cps[i].dn as its rn
      int blocked = 0;
      for (uint32_t j = 0; j < ncp; j++) {
        if (i != j && !cps[j].done && !strcmp(cps[i].dn, cps[j].rn)) { blocked = 1; break; }
      }
      if (!blocked) {
        textAdd(e->out, "%s=%s;", cps[i].dn, cps[i].rn);
        cps[i].done = 1u;
        rem--;
        progress = 1;
      }
    }
    if (!progress) {
      // Break a cycle using the single shared temp for this type class
      for (uint32_t i = 0; i < ncp; i++) {
        if (cps[i].done) continue;
        const char *tn = kTmp[cps[i].cls < 7u ? cps[i].cls : 0u];
        textAdd(e->out, "%s=%s;", tn, cps[i].dn);
        for (uint32_t j = 0; j < ncp; j++) {
          if (!cps[j].done && !strcmp(cps[j].rn, cps[i].dn)) snprintf(cps[j].rn, sizeof cps[j].rn, "%s", tn);
        }
        break;
      }
    }
  }
  textAdd(e->out, "\n");
  if (cps != stack_cp) free(cps);
}

// Compute immediate post-dominators for structured if/else recovery
void v2ComputePostDom(V2Func *fn) {
  uint32_t nb = fn->nblock;
  uint32_t nv = nb + 1u; // node nb = virtual exit
  int32_t *ip = (int32_t *)malloc((size_t)nv * sizeof *ip);
  int32_t *rev_rpo = (int32_t *)malloc((size_t)nv * sizeof *rev_rpo);
  uint32_t *rev_ord = (uint32_t *)malloc((size_t)nv * sizeof *rev_ord);
  uint8_t *vis = (uint8_t *)calloc(nv, 1u);
  uint32_t *stk_n = (uint32_t *)malloc((size_t)nv * sizeof *stk_n);
  uint32_t *stk_i = (uint32_t *)malloc((size_t)nv * sizeof *stk_i);
  uint32_t *post = (uint32_t *)malloc((size_t)nv * sizeof *post);
  if (!ip || !rev_rpo || !rev_ord || !vis || !stk_n || !stk_i || !post) {
    free(ip); free(rev_rpo); free(rev_ord); free(vis); free(stk_n); free(stk_i); free(post);
    for (uint32_t b = 0; b < nb; b++) fn->blocks[b].ipdom = -1;
    return;
  }
  for (uint32_t i = 0; i < nv; i++) { ip[i] = -1; rev_rpo[i] = -1; }

  // Build exact reverse-CFG DFS postorder rooted at virtual exit `nb` (children = exit blocks,
  // then any remaining reachable blocks in loops with no exit, walking bk->preds[]).
  uint32_t npost = 0u;
  // Collect virtual exit's reverse-CFG neighbors (exit blocks first)
  uint32_t *vexit_ch = (uint32_t *)malloc((size_t)(nb ? nb : 1u) * sizeof *vexit_ch);
  uint32_t nvexit = 0u;
  if (!vexit_ch) {
    free(ip); free(rev_rpo); free(rev_ord); free(vis); free(stk_n); free(stk_i); free(post);
    for (uint32_t b = 0; b < nb; b++) fn->blocks[b].ipdom = -1;
    return;
  }
  for (int ri = (int)fn->nrpo - 1; ri >= 0; ri--) {
    uint32_t b = fn->rpo[ri];
    if (fn->blocks[b].nsucc == 0u) vexit_ch[nvexit++] = b;
  }
  uint32_t sp = 0u;
  vis[nb] = 1u;
  stk_n[sp] = nb; stk_i[sp] = 0u; sp++;
  while (sp > 0u) {
    uint32_t u = stk_n[sp - 1u];
    uint32_t idx = stk_i[sp - 1u];
    if (u == nb) {
      if (idx < nvexit) {
        stk_i[sp - 1u] = idx + 1u;
        uint32_t c = vexit_ch[idx];
        if (!vis[c]) { vis[c] = 1u; stk_n[sp] = c; stk_i[sp] = 0u; sp++; }
      } else {
        post[npost++] = nb;
        sp--;
      }
    } else {
      const V2Block *ub = &fn->blocks[u];
      if (idx < ub->npred) {
        stk_i[sp - 1u] = idx + 1u;
        uint32_t p = ub->preds[idx];
        if (p < nb && fn->blocks[p].reachable && !vis[p]) {
          vis[p] = 1u; stk_n[sp] = p; stk_i[sp] = 0u; sp++;
        }
      } else {
        post[npost++] = u;
        sp--;
      }
    }
  }
  free(vexit_ch);

  // Reverse postorder of reversed CFG: rev_ord[0] == nb (rev_rpo[nb] == 0)
  for (uint32_t i = 0; i < npost; i++) {
    uint32_t u = post[npost - 1u - i];
    rev_ord[i] = u;
    rev_rpo[u] = (int32_t)i;
  }
  ip[nb] = (int32_t)nb;

  // Exact Cooper-Harvey-Kennedy immediate post-dominators in reverse-CFG RPO
  int max_iter = (int)npost + 16;
  if (max_iter < 64) max_iter = 64;
  int changed = 1;
  for (int iter = 0; iter < max_iter && changed; iter++) {
    changed = 0;
    for (uint32_t ri = 1u; ri < npost; ri++) {
      uint32_t b = rev_ord[ri];
      const V2Block *bk = &fn->blocks[b];
      int32_t new_ip = -1;
      if (bk->nsucc == 0u) {
        new_ip = (int32_t)nb;
      } else {
        for (uint8_t s = 0; s < bk->nsucc; s++) {
          int32_t nx = bk->succ[s];
          if (nx < 0 || (uint32_t)nx >= nb || rev_rpo[nx] < 0) { new_ip = (int32_t)nb; break; }
          if (ip[nx] < 0) continue;
          if (new_ip < 0) { new_ip = nx; continue; }
          int32_t f1 = new_ip, f2 = nx;
          int guard = 0;
          while (f1 != f2 && guard++ < (int)npost + 4) {
            while (rev_rpo[f1] > rev_rpo[f2]) f1 = ip[f1];
            while (rev_rpo[f2] > rev_rpo[f1]) f2 = ip[f2];
          }
          new_ip = (f1 == f2) ? f1 : (int32_t)nb;
        }
      }
      if (new_ip >= 0 && ip[b] != new_ip) { ip[b] = new_ip; changed = 1; }
    }
  }
  if (changed) {
    for (uint32_t b = 0; b < nb; b++) fn->blocks[b].ipdom = -1;
  } else {
    for (uint32_t b = 0; b < nb; b++) {
      fn->blocks[b].ipdom = (ip[b] >= 0 && (uint32_t)ip[b] < nb) ? ip[b] : -1;
    }
  }
  free(ip); free(rev_rpo); free(rev_ord); free(vis); free(stk_n); free(stk_i); free(post);
}

// Compute exact natural loop body for header `hdr` and return its unique exit block:
//   >= 0 : unique external exit block
//   -1   : no external exit (return-only / infinite loop)
//   -2   : multiple distinct external exits (cannot structure with single `break;`)
static int32_t e2FindLoopExit(const V2Func *fn, uint32_t hdr) {
  uint32_t nb = fn->nblock;
  uint8_t *in_loop = (uint8_t *)calloc(nb ? nb : 1u, 1u);
  uint32_t *stk = (uint32_t *)malloc((size_t)(nb ? nb : 1u) * sizeof *stk);
  if (!in_loop || !stk) { free(in_loop); free(stk); return -2; }
  uint32_t top = 0u;
  in_loop[hdr] = 1u;
  const V2Block *hb = &fn->blocks[hdr];
  for (uint32_t k = 0; k < hb->npred; k++) {
    uint32_t p = hb->preds[k];
    if (p < nb && v2Dominates(fn, hdr, p) && !in_loop[p]) {
      in_loop[p] = 1u;
      stk[top++] = p;
    }
  }
  while (top > 0u) {
    uint32_t u = stk[--top];
    const V2Block *ub = &fn->blocks[u];
    for (uint32_t k = 0; k < ub->npred; k++) {
      uint32_t p = ub->preds[k];
      if (p < nb && !in_loop[p]) {
        in_loop[p] = 1u;
        stk[top++] = p;
      }
    }
  }
  int32_t ex = -1;
  for (uint32_t b = 0; b < nb; b++) {
    if (!in_loop[b]) continue;
    const V2Block *bk = &fn->blocks[b];
    for (uint8_t s = 0; s < bk->nsucc; s++) {
      int32_t nx = bk->succ[s];
      if (nx < 0 || (uint32_t)nx >= nb || in_loop[nx]) continue;
      if (ex == -1) ex = nx;
      else if (ex != nx) { ex = -2; break; }
    }
    if (ex == -2) break;
  }
  free(in_loop);
  free(stk);
  return ex;
}

// Collect an acyclic forward-RPO DAG sub-region reached from `blk`'s successors before `{sub_stop, lhdr, lexit}`.
// Returns number of collected blocks (>0) in strict RPO order in `out_blks`, or -1 if cyclic/unstructured.
static int e2CollectAcyclicDag(const V2Func *fn, uint32_t blk, int32_t sub_stop, int32_t lhdr, int32_t lexit,
                               const uint8_t *outer_vis, uint32_t *out_blks, uint32_t cap) {
  uint32_t nb = fn->nblock;
  uint8_t *in_reg = (uint8_t *)calloc(nb ? nb : 1u, 1u);
  uint32_t *q = (uint32_t *)malloc((size_t)(nb ? nb : 1u) * sizeof *q);
  if (!in_reg || !q) { free(in_reg); free(q); return -1; }
  uint32_t qh = 0u, qt = 0u;
  const V2Block *b0 = &fn->blocks[blk];
  for (uint8_t s = 0; s < b0->nsucc; s++) {
    int32_t nx = b0->succ[s];
    if (nx < 0 || (uint32_t)nx >= nb || nx == sub_stop || nx == lhdr || nx == lexit) continue;
    if (!fn->blocks[nx].reachable || (outer_vis && outer_vis[nx])) { free(in_reg); free(q); return -1; }
    if (!in_reg[nx]) { in_reg[nx] = 1u; q[qt++] = (uint32_t)nx; }
  }
  int ok = (qt > 0u);
  while (qh < qt && ok) {
    uint32_t u = q[qh++];
    const V2Block *ub = &fn->blocks[u];
    if (ub->header) { ok = 0; break; } // loop inside non-tree branch -> conservative fallback
    for (uint8_t s = 0; s < ub->nsucc; s++) {
      int32_t nx = ub->succ[s];
      if (nx < 0 || (uint32_t)nx >= nb || nx == sub_stop || nx == lhdr || nx == lexit) continue;
      if (!fn->blocks[nx].reachable || (outer_vis && outer_vis[nx])) { ok = 0; break; }
      if (fn->blocks[nx].rpo <= ub->rpo) { ok = 0; break; } // must be strictly forward in RPO!
      if (!in_reg[nx]) { in_reg[nx] = 1u; q[qt++] = (uint32_t)nx; }
    }
  }
  int nout = 0;
  if (ok) {
    for (uint32_t ri = 0; ri < fn->nrpo; ri++) {
      uint32_t u = fn->rpo[ri];
      if (in_reg[u]) {
        if (out_blks && (uint32_t)nout < cap) out_blks[nout] = u;
        nout++;
      }
    }
  }
  free(in_reg);
  free(q);
  return ok ? nout : -1;
}

// Check if structured emission covers every reachable block cleanly without duplication.
// Uses tail-iteration on straight-line/merge continuations (O(1) stack on 1000-block chains!)
// and records `is_dag_blk[blk]` so e2EmitStructured never re-runs e2CheckStruct.
static int e2CheckStruct(const V2Func *fn, uint32_t blk, int32_t stop, int32_t lhdr, int32_t lexit,
                         uint8_t *vis, uint8_t *is_dag_blk, int depth) {
  if (depth > 256) return 0;
  for (;;) {
    if ((int32_t)blk == stop) return 1;
    if (blk >= fn->nblock || !fn->blocks[blk].reachable) return 0;
    if (vis[blk]) return 0;
    const V2Block *bk = &fn->blocks[blk];
    if (bk->header && (int32_t)blk != lhdr) {
      int32_t ex = e2FindLoopExit(fn, blk);
      if (ex == -2) return 0; // multi-exit loop -> switch fallback
      if (!e2CheckStruct(fn, blk, ex, (int32_t)blk, ex, vis, is_dag_blk, depth + 1)) return 0;
      if (ex >= 0 && ex != stop && ex != lexit) { blk = (uint32_t)ex; continue; }
      return 1;
    }
    vis[blk] = 1u;
    if (bk->nsucc == 0u) return 1;
    if (bk->nsucc == 1u) {
      int32_t nx = bk->succ[0];
      if (nx == lhdr || nx == lexit || nx == stop) return 1;
      blk = (uint32_t)nx;
      continue;
    }
    // Conditional branch: both arms converge at ipdom (or loop_hdr / loop_exit / stop / END)
    int32_t m = bk->ipdom;
    if (m == (int32_t)blk || m == lhdr || m == lexit) m = -1;
    int32_t sub_stop = (m >= 0) ? m : stop;
    uint32_t nb = fn->nblock;
    uint8_t *snap = (uint8_t *)malloc(nb ? nb : 1u);
    if (!snap) return 0;
    memcpy(snap, vis, nb);
    int tree_ok = 1;
    for (int s = 0; s < 2 && tree_ok; s++) {
      int32_t nx = bk->succ[s];
      if (nx == lhdr || nx == lexit || nx == sub_stop) continue;
      if (!e2CheckStruct(fn, (uint32_t)nx, sub_stop, lhdr, lexit, vis, is_dag_blk, depth + 1)) tree_ok = 0;
    }
    if (!tree_ok) {
      memcpy(vis, snap, nb);
      uint32_t *dag = (uint32_t *)malloc((size_t)(nb ? nb : 1u) * sizeof *dag);
      int ndag = dag ? e2CollectAcyclicDag(fn, blk, sub_stop, lhdr, lexit, vis, dag, nb) : -1;
      if (ndag <= 0) { free(dag); free(snap); return 0; }
      for (int i = 0; i < ndag; i++) vis[dag[i]] = 1u;
      if (is_dag_blk) is_dag_blk[blk] = 1u;
      free(dag);
    }
    free(snap);
    if (m >= 0 && m != stop && m != lexit && m != lhdr) { blk = (uint32_t)m; continue; }
    return 1;
  }
}

// What the branch at the end of block blk tests: its value, or the lane's own mask where the branch was handed to the lane and the question itself is not written anywhere (skip_any). Testing the value then
// reads whatever its variable held before (until 30 Dec 2026 the jump table below did).
static void e2FmtCond(const Emit2 *e, uint32_t blk, const V2Inst *term, char cb[64]) {
  V2Val v = e->fn->args[term->arg_off];
  if (e->promote_blk && e->promote_blk[blk] && e->skip_any && e->skip_any[e->fn->def_inst[v]]) v = e->fn->args[e->fn->insts[e->fn->def_inst[v]].arg_off];
  e2FmtVal(e, v, cb);
}
static void e2EmitDagEdge(Emit2 *e, uint32_t from_blk, int32_t to_blk, int32_t sub_stop, int32_t lhdr, int32_t lexit, int dgid) {
  e2EmitPhiCopies(e, from_blk, (uint32_t)to_blk);
  if (to_blk == lhdr) textAdd(e->out, "continue;\n");
  else if (to_blk == lexit) textAdd(e->out, "break;\n");
  else if (to_blk == sub_stop) textAdd(e->out, "_dg%d = 0xffffffffu;\n", dgid);
  else textAdd(e->out, "_dg%d = %uu;\n", dgid, (uint32_t)to_blk);
}

// Evaluate what SSA value `v` produces on lanes where `m_bdd == FALSE` (stripping PSEL chains & inner PHIs gated by `<= m_bdd`).
static V2Val e2ValWhenNotM(const V2Func *fn, V2Val v, BddId m_bdd, int *steps) {
  if (*steps <= 0 || v >= fn->nval) return v;
  (*steps)--;
  const V2Inst *in = &fn->insts[fn->def_inst[v]];
  if (in->kind == V2_OP_PSEL && in->nargs == 3u) {
    V2Val pv = fn->args[in->arg_off];
    if (pv < fn->nval && fn->val_bdd[pv] != BDD_NONE && bddImplies((BddTab *)&fn->bdd, fn->val_bdd[pv], m_bdd)) {
      return e2ValWhenNotM(fn, fn->args[in->arg_off + 2u], m_bdd, steps);
    }
  }
  if (in->kind == V2_OP_PHI && in->nargs > 0u) {
    V2Val common = V2_VAL_NONE;
    for (uint32_t a = 0; a < in->nargs; a++) {
      V2Val ev = e2ValWhenNotM(fn, fn->args[in->arg_off + a], m_bdd, steps);
      if (common == V2_VAL_NONE) common = ev;
      else if (ev != common) return v;
    }
    if (common != V2_VAL_NONE) return common;
  }
  return v;
}

// Bottom-up C1-C4 EXEC-mask-to-control planner: promotes single-entry/single-exit `if (ANY(m)) { R }`
// into native per-lane SIMT `if (m) { R }` whenever R has no unpromoted cross-lane ops, no pixel implicit-LOD
// sample, all side-effects are already gated by `<= m`, and all exit PHIs preserve `!m` lane values!
void v2PlanPromotions(V2Func *fn, uint8_t *promote_blk, uint8_t *skip_any) {
  v2ComputeUseCounts(fn);
  uint32_t nb = fn->nblock;
  uint8_t *in_r = (uint8_t *)malloc(nb ? nb : 1u);
  uint32_t *q = (uint32_t *)malloc((size_t)(nb ? nb : 1u) * sizeof *q);
  if (!in_r || !q) { free(in_r); free(q); return; }

  for (int ri = (int)fn->nrpo - 1; ri >= 0; ri--) {
    uint32_t blk = fn->rpo[ri];
    const V2Block *bk = &fn->blocks[blk];
    if (bk->nsucc != 2u || bk->ninst == 0u) continue;
    const V2Inst *term = &fn->insts[bk->insts[bk->ninst - 1u]];
    if (term->kind != V2_OP_BRANCH || term->nargs < 1u) continue;
    V2Val cond_v = fn->args[term->arg_off];
    if (cond_v >= fn->nval) continue;
    uint32_t any_id = fn->def_inst[cond_v];
    const V2Inst *ci = &fn->insts[any_id];
    if (ci->kind != V2_OP_ANY || ci->nargs != 1u) continue;
    V2Val m_val = fn->args[ci->arg_off];
    if (m_val >= fn->nval) continue;
    BddId m_bdd = fn->val_bdd[m_val];
    if (m_bdd == BDD_NONE || m_bdd == BDD_TRUE || m_bdd == BDD_FALSE) continue;

    int32_t m = bk->ipdom;
    if (m < 0 || (uint32_t)m >= nb || m == (int32_t)blk) continue;
    int32_t act_blk  = term->aux0 ? bk->succ[1] : bk->succ[0];
    int32_t skip_blk = term->aux0 ? bk->succ[0] : bk->succ[1];
    if (skip_blk != m || act_blk == m || act_blk < 0 || (uint32_t)act_blk >= nb) continue;

    // Collect single-entry region R from act_blk up to m
    memset(in_r, 0, nb);
    uint32_t qh = 0u, qt = 0u;
    in_r[act_blk] = 1u;
    q[qt++] = (uint32_t)act_blk;
    int ok = 1;
    while (qh < qt && ok) {
      uint32_t u = q[qh++];
      const V2Block *ub = &fn->blocks[u];
      if (!ub->reachable || ub->header || ub->nsucc == 0u || !v2Dominates(fn, (uint32_t)act_blk, u)) {
        ok = 0; break;
      }
      // Check every instruction inside u
      for (uint32_t k = 0; k < ub->ninst && ok; k++) {
        uint32_t iid = ub->insts[k];
        const V2Inst *in = &fn->insts[iid];
        if (in->flags & V2_F_DEAD) continue;
        switch (in->kind) {
          case V2_OP_BALLOT:
          case V2_OP_READFIRSTLANE:
          case V2_OP_READLANE:
          case V2_OP_WRITELANE:
          case V2_OP_PERMLANE:
          case V2_OP_DPP:
          case V2_OP_DPP_VALID:
          case V2_OP_PIXEL_REDUCE:
          case V2_OP_MBCNT:
          case V2_OP_WQM:
          case V2_OP_BARRIER:
          case V2_OP_KILL:
            ok = 0; break;
          case V2_OP_LDS_OP:
            if (in->aux1 == 1u || in->aux1 == 2u) ok = 0; // ds_swizzle / ds_bpermute are cross-lane!
            break;
          case V2_OP_ANY:
            if (in->aux0 != 2u && !skip_any[iid]) ok = 0; // only allow per-lane or already-promoted inner ANY!
            break;
          default:
            break;
        }
        if (!ok) break;
        if (in->kind == V2_OP_IMG_OP) {
          const char *inm = fn->c->op[in->aux0].i.row->name;
          if (!strcmp(inm, "image_get_lod") ||
              (!strncmp(inm, "image_sample", 12) && !strstr(inm, "_lz") && !strstr(inm, "_l") && !strstr(inm, "_d"))) {
            ok = 0; break;
          }
        }
        if ((in->flags & V2_F_SIDE_FX) && in->kind != V2_OP_FENCE && in->kind != V2_OP_END) {
          if (!(in->flags & V2_F_HAS_EXEC) || in->nargs == 0u) { ok = 0; break; }
          V2Val ev = fn->args[in->arg_off + in->nargs - 1u];
          if (ev >= fn->nval || fn->val_bdd[ev] == BDD_NONE || !bddImplies(&fn->bdd, fn->val_bdd[ev], m_bdd)) {
            ok = 0; break;
          }
        }
      }
      if (!ok) break;
      for (uint8_t s = 0; s < ub->nsucc; s++) {
        int32_t nx = ub->succ[s];
        if (nx == m) continue;
        if (nx < 0 || (uint32_t)nx >= nb || fn->blocks[nx].rpo <= ub->rpo) { ok = 0; break; }
        if (!in_r[nx]) { in_r[nx] = 1u; q[qt++] = (uint32_t)nx; }
      }
    }
    if (!ok) continue;

    // Check every PHI at merge block m preserves `!m` lanes identically!
    const V2Block *mb = &fn->blocks[m];
    for (uint32_t k = 0; k < mb->nphi && ok; k++) {
      const V2Inst *phi = &fn->insts[mb->phis[k]];
      if (phi->flags & V2_F_DEAD) continue;
      // If `!m` lanes never observe phi->dst after merge m, any `!m` value is sound!
      if (phi->dst < fn->nval_demand && fn->val_demand[phi->dst] != BDD_NONE &&
          bddImplies(&fn->bdd, fn->val_demand[phi->dst], m_bdd)) {
        continue;
      }
      V2Val v_skip = V2_VAL_NONE;
      for (uint32_t a = 0; a < phi->nargs; a++) {
        if (fn->phi_blks[phi->arg_off + a] == blk) { v_skip = fn->args[phi->arg_off + a]; break; }
      }
      if (v_skip == V2_VAL_NONE) { ok = 0; break; }
      for (uint32_t a = 0; a < phi->nargs; a++) {
        uint32_t pb = fn->phi_blks[phi->arg_off + a];
        if (pb < nb && in_r[pb]) {
          V2Val vr = fn->args[phi->arg_off + a];
          int steps = 64;
          if (e2ValWhenNotM(fn, vr, m_bdd, &steps) != v_skip) { ok = 0; break; }
        }
      }
    }
    if (!ok) continue;

    promote_blk[blk] = 1u;
    if (fn->use_cnt[cond_v] == 1u) skip_any[any_id] = 1u;
  }
  free(in_r);
  free(q);
}

// SHADER_FORM_OWN on this route: the questions that the converter's proof (gpuc2OwnAsks) shows to be the lane's own, beside those above. It also knows parts whose other values nobody reads, ways out of a loop, and an
// if with two sides. A question that decides about several branches goes to the lane at all of them or at none.
static void e2PlanOwn(V2Func *fn, uint8_t *promote_blk, uint8_t *skip_any) {
  uint8_t *own = (uint8_t *)calloc(fn->ninst + 1u, 1u);
  if (!own || !gpuc2OwnAsks(fn, own)) { free(own); return; }
  for (uint32_t b = 0; b < fn->nblock; b++) {
    const V2Block *bk = &fn->blocks[b];
    if (!bk->reachable || !bk->ninst) continue;
    const V2Inst *term = &fn->insts[bk->insts[bk->ninst - 1u]];
    if (term->kind != V2_OP_BRANCH || !term->nargs || fn->args[term->arg_off] >= fn->nval) continue;
    const uint32_t id = fn->def_inst[fn->args[term->arg_off]];
    if (own[id]) promote_blk[b] = skip_any[id] = 1u;
  }
  free(own);
}

// Sound post-opt tg64 local-ANY planner directly on the final V2Func IR:
// Converts `ANY(m)` (which costs a threadgroup_barrier in tg64) to 1-cycle `simd_any(m)` (aux0 = 1u)
// ONLY when proven deadlock-free AND uniform-state-preserving on the actual emitted CFG:
//   1. `cond_v` is used solely by `blk`'s V2_OP_BRANCH (never leaks past `blk`).
//   2. Every block `u` reachable from `succ[0]`/`succ[1]` before `m = ipdom(blk)` is dominated by `blk`,
//      does not hit V2_OP_END, and contains ZERO live tg64 barrier ops (BARRIER/BALLOT/RFL/READLANE/ANY0).
//   3. Merge block `m` has ZERO live wave-uniform PHIs (so SIMD0 & SIMD1 leave `m` with identical uniform state!).
static void e2PlanTg64LocalAny(V2Func *fn, const uint8_t *skip_any, int is_struct, const uint8_t *is_dag_blk) {
  if (!fn->c->tg64) return;
  uint32_t nb = fn->nblock;
  uint8_t *in_r = (uint8_t *)malloc(nb ? nb : 1u);
  uint32_t *q = (uint32_t *)malloc((size_t)(nb ? nb : 1u) * sizeof *q);
  if (!in_r || !q) { free(in_r); free(q); return; }

  for (int pass = 0; pass < 4; pass++) {
    int ch = 0;
    for (int ri = (int)fn->nrpo - 1; ri >= 0; ri--) {
      uint32_t blk = fn->rpo[ri];
      if (is_struct && is_dag_blk && is_dag_blk[blk]) continue;
    const V2Block *bk = &fn->blocks[blk];
    if (bk->nsucc != 2u || bk->ninst == 0u) continue;
    const V2Inst *term = &fn->insts[bk->insts[bk->ninst - 1u]];
    if (term->kind != V2_OP_BRANCH || term->nargs < 1u) continue;
    V2Val cond_v = fn->args[term->arg_off];
    if (cond_v >= fn->nval || fn->use_cnt[cond_v] != 1u) continue;
    uint32_t any_id = fn->def_inst[cond_v];
    V2Inst *ci = &fn->insts[any_id];
    if ((ci->flags & V2_F_DEAD) || ci->kind != V2_OP_ANY || ci->aux0 != 0u) continue;
    if (skip_any && skip_any[any_id]) continue;

    int32_t m = bk->ipdom;
    if (m < 0 || (uint32_t)m >= nb || m == (int32_t)blk) continue;

    // Check merge block `m` has no live wave-uniform PHIs (otherwise SIMD0/SIMD1 uniform state could diverge!)
    const V2Block *mb = &fn->blocks[m];
    int ok = 1;
    for (uint32_t k = 0; k < mb->nphi; k++) {
      const V2Inst *phi = &fn->insts[mb->phis[k]];
      if (phi->flags & V2_F_DEAD) continue;
      if (phi->uni >= V2_UNI_SIMD32) { ok = 0; break; }
    }
    if (!ok) continue;

    memset(in_r, 0, nb);
    uint32_t qh = 0u, qt = 0u;
    for (int s = 0; s < 2; s++) {
      int32_t sb = bk->succ[s];
      if (sb == m) continue;
      if (sb < 0 || (uint32_t)sb >= nb || !v2Dominates(fn, blk, (uint32_t)sb)) { ok = 0; break; }
      if (!in_r[sb]) { in_r[sb] = 1u; q[qt++] = (uint32_t)sb; }
    }
    while (qh < qt && ok) {
      uint32_t u = q[qh++];
      const V2Block *ub = &fn->blocks[u];
      if (!ub->reachable || ub->nsucc == 0u || !v2Dominates(fn, blk, u)) { ok = 0; break; }
      for (uint32_t k = 0; k < ub->ninst && ok; k++) {
        uint32_t iid = ub->insts[k];
        const V2Inst *in = &fn->insts[iid];
        if (in->flags & V2_F_DEAD) continue;
        if (in->kind == V2_OP_BARRIER || in->kind == V2_OP_BALLOT ||
            in->kind == V2_OP_READFIRSTLANE || in->kind == V2_OP_READLANE ||
            in->kind == V2_OP_WRITELANE || in->kind == V2_OP_PERMLANE ||
            in->kind == V2_OP_DPP || in->kind == V2_OP_MBCNT ||
            in->kind == V2_OP_WQM || in->kind == V2_OP_SENDMSG ||
            in->kind == V2_OP_PIXEL_REDUCE || in->kind == V2_OP_END ||
            (in->kind == V2_OP_LDS_OP && (in->aux1 == 1u || in->aux1 == 2u))) {
          ok = 0; break;
        }
        if (in->kind == V2_OP_ANY && in->aux0 == 0u && !(skip_any && skip_any[iid])) {
          ok = 0; break;
        }
      }
      if (!ok) break;
      for (uint8_t s = 0; s < ub->nsucc; s++) {
        int32_t nx = ub->succ[s];
        if (nx == m) continue;
        if (nx < 0 || (uint32_t)nx >= nb || !v2Dominates(fn, blk, (uint32_t)nx)) { ok = 0; break; }
        if (!in_r[nx]) { in_r[nx] = 1u; q[qt++] = (uint32_t)nx; }
      }
    }
    if (ok) { ci->aux0 = 1u; ch = 1; }
  }
    if (!ch) break;
  }
  free(in_r);
  free(q);
}

#include "nest.h"

static void e2EmitStructured(Emit2 *e, uint32_t blk, int32_t stop, int32_t lhdr, int32_t lexit) {
  for (;;) {
    if (e->err || (int32_t)blk == stop) return;
    const V2Block *bk = &e->fn->blocks[blk];
    if (bk->header && (int32_t)blk != lhdr) {
      int32_t ex = e2FindLoopExit(e->fn, blk);
      textAdd(e->out, "for (;;) {\n");
      e2EmitStructured(e, blk, ex, (int32_t)blk, ex);
      textAdd(e->out, "}\n");
      if (ex >= 0 && ex != stop && ex != lexit) { blk = (uint32_t)ex; continue; }
      return;
    }
    e2EmitBlockInsts(e, bk);
    if (bk->ninst == 0u || e->err) return;
    const V2Inst *term = &e->fn->insts[bk->insts[bk->ninst - 1u]];
    if (term->kind == V2_OP_END) {
      textAdd(e->out, "END\n");
      return;
    }
    if (term->kind == V2_OP_JUMP) {
      int32_t nx = bk->succ[0];
      e2EmitPhiCopies(e, blk, (uint32_t)nx);
      if (nx == lhdr) { textAdd(e->out, "continue;\n"); return; }
      if (nx == lexit) { textAdd(e->out, "break;\n"); return; }
      if (nx != stop) { blk = (uint32_t)nx; continue; }
      return;
    }
    if (term->kind == V2_OP_BRANCH) {
      char cb[64];
      e2FmtCond(e, blk, term, cb);
      int32_t m = bk->ipdom;
      if (m == (int32_t)blk || m == lhdr || m == lexit) m = -1;
      int32_t sub_stop = (m >= 0) ? m : stop;
      uint32_t nb = e->fn->nblock;
      int tree_ok = !(e->is_dag_blk && e->is_dag_blk[blk]);

      if (tree_ok) {
        int prom = (e->promote_blk && e->promote_blk[blk]);
        BddId m_bdd = BDD_TRUE;
        if (prom) {
          V2Val cond_v = e->fn->args[term->arg_off];
          V2Val m_val = e->fn->args[e->fn->insts[e->fn->def_inst[cond_v]].arg_off];
          e2FmtVal(e, m_val, cb);
          m_bdd = (m_val < e->fn->nval && e->fn->val_bdd[m_val] != BDD_NONE) ? e->fn->val_bdd[m_val] : BDD_TRUE;
        }
        textAdd(e->out, "if (%s%s) {\n", term->aux0 ? "!" : "", cb);
        int32_t t0 = bk->succ[0];
        BddId prev_lp = e->lane_pred;
        if (prom && !term->aux0) e->lane_pred = bddAnd(&e->fn->bdd, prev_lp, m_bdd);
        e2EmitPhiCopies(e, blk, (uint32_t)t0);
        if (t0 == lhdr) textAdd(e->out, "continue;\n");
        else if (t0 == lexit) textAdd(e->out, "break;\n");
        else if (t0 != sub_stop) e2EmitStructured(e, (uint32_t)t0, sub_stop, lhdr, lexit);
        e->lane_pred = prev_lp;
        textAdd(e->out, "} else {\n");
        int32_t t1 = bk->succ[1];
        if (prom && term->aux0) e->lane_pred = bddAnd(&e->fn->bdd, prev_lp, m_bdd);
        e2EmitPhiCopies(e, blk, (uint32_t)t1);
        if (t1 == lhdr) textAdd(e->out, "continue;\n");
        else if (t1 == lexit) textAdd(e->out, "break;\n");
        else if (t1 != sub_stop) e2EmitStructured(e, (uint32_t)t1, sub_stop, lhdr, lexit);
        e->lane_pred = prev_lp;
        textAdd(e->out, "}\n");
      } else {
        // Localized loop-free forward-RPO DAG dispatch for short-circuit diamonds!
        uint32_t *dag = (uint32_t *)malloc((size_t)(nb ? nb : 1u) * sizeof *dag);
        int ndag = dag ? e2CollectAcyclicDag(e->fn, blk, sub_stop, lhdr, lexit, NULL, dag, nb) : -1;
        if ((e->fn->c->p->forms & SHADER_FORM_TEXT) && e->fn->c->p->stage == GPU_COMPUTE && e2EmitNested(e, blk, dag, ndag, sub_stop, lhdr, lexit)) {
          free(dag);
          if (e->err) return;
          if (m >= 0 && m != stop && m != lexit && m != lhdr) { blk = (uint32_t)m; continue; }
          return;
        }
        int dgid = ++e->temp_id;
        textAdd(e->out, "{\nuint _dg%d = 0xffffffffu;\nif (%s%s) {\n", dgid, term->aux0 ? "!" : "", cb);
        e2EmitDagEdge(e, blk, bk->succ[0], sub_stop, lhdr, lexit, dgid);
        textAdd(e->out, "} else {\n");
        e2EmitDagEdge(e, blk, bk->succ[1], sub_stop, lhdr, lexit, dgid);
        textAdd(e->out, "}\n");
        for (int di = 0; di < ndag && !e->err; di++) {
          uint32_t u = dag[di];
          const V2Block *ub = &e->fn->blocks[u];
          textAdd(e->out, "if (_dg%d == %uu) {\n", dgid, u);
          e2EmitBlockInsts(e, ub);
          if (ub->ninst > 0u && !e->err) {
            const V2Inst *ut = &e->fn->insts[ub->insts[ub->ninst - 1u]];
            if (ut->kind == V2_OP_END) {
              textAdd(e->out, "END\n");
            } else if (ut->kind == V2_OP_JUMP) {
              e2EmitDagEdge(e, u, ub->succ[0], sub_stop, lhdr, lexit, dgid);
            } else if (ut->kind == V2_OP_BRANCH) {
              char ucb[64];
              e2FmtCond(e, u, ut, ucb);
              textAdd(e->out, "if (%s%s) {\n", ut->aux0 ? "!" : "", ucb);
              e2EmitDagEdge(e, u, ub->succ[0], sub_stop, lhdr, lexit, dgid);
              textAdd(e->out, "} else {\n");
              e2EmitDagEdge(e, u, ub->succ[1], sub_stop, lhdr, lexit, dgid);
              textAdd(e->out, "}\n");
            }
          }
          textAdd(e->out, "}\n");
        }
        textAdd(e->out, "}\n");
        free(dag);
      }
      if (m >= 0 && m != stop && m != lexit && m != lhdr) { blk = (uint32_t)m; continue; }
    }
    return;
  }
}

// Ramsey's "Beyond Relooper" structured emitter for arbitrary reducible CFGs (handles multi-exit loops,
// 13,890-block megashaders like giant32x1, etc. with ZERO switch(_go) and bounded nesting depth!).
typedef struct {
  int loop, block, id, noDo, escaped, hitParent, escapedFurther;
} R2Frame;

typedef struct {
  Emit2    *e;
  const V2Func *fn;
  R2Frame  *f;
  int       nf, ifDepth, nextId;
  uint8_t  *merge;
  int32_t  *domIn, *domOut, *domOrder, *mergeLast;
  int32_t  *mHead, *mNext; // idom -> list of merge children sorted by rpo ascending
} R2Ctx;

static inline int r2InDom(const R2Ctx *r, int anc, int node) {
  return anc >= 0 && node >= 0 && r->domIn[anc] >= 0 && r->domIn[node] >= 0 &&
         r->domIn[anc] <= r->domIn[node] && r->domIn[node] < r->domOut[anc];
}
static inline int r2TreeChild(const R2Ctx *r, int from, int to) {
  return to >= 0 && r->fn->blocks[to].rpo > r->fn->blocks[from].rpo && !r->merge[to] && r->fn->blocks[to].idom == from;
}
static int r2TailNoMerges(const R2Ctx *r, int u, int y, int depth);
static int r2TailTo(const R2Ctx *r, int u, int y, int depth) {
  if (depth > 16 || r->fn->blocks[u].header) return 0;
  int ml = r->mergeLast[u];
  if (ml >= 0) {
    for (int t = r->domIn[u]; t < r->domOut[u]; t++) {
      if (t >= r->domIn[ml] && t < r->domOut[ml]) { t = r->domOut[ml] - 1; continue; }
      int v = r->domOrder[t];
      const V2Block *bv = &r->fn->blocks[v];
      for (uint8_t k = 0; k < bv->nsucc; k++) if (!r2InDom(r, u, bv->succ[k])) return 0;
    }
    return r2TailTo(r, ml, y, depth + 1);
  }
  return r2TailNoMerges(r, u, y, depth);
}
static int r2TailNoMerges(const R2Ctx *r, int u, int y, int depth) {
  if (depth > 16) return 0;
  const V2Block *x = &r->fn->blocks[u];
  if (x->nsucc == 0u) return 1;
  if (x->nsucc == 1u) {
    int w = x->succ[0];
    if (w == y) return 1;
    if (r2TreeChild(r, u, w)) return r2TailTo(r, w, y, depth + 1);
    return 0;
  }
  int w0 = x->succ[0], w1 = x->succ[1];
  if (w0 == y && w1 == y) return 1;
  if (w0 == y && r2TreeChild(r, u, w1)) return r2TailTo(r, w1, y, depth + 1);
  if (w1 == y && r2TreeChild(r, u, w0)) return r2TailTo(r, w0, y, depth + 1);
  if (r2TreeChild(r, u, w0) && r2TreeChild(r, u, w1))
    return r2TailTo(r, w0, y, depth + 1) && r2TailTo(r, w1, y, depth + 1);
  return 0;
}
static int r2CanOmitDo(const R2Ctx *r, int b, const int *ys, int n) {
  if (r->ifDepth >= 48 || n <= 0) return 0;
  int y = ys[n - 1];
  if (n == 1) return r2TailNoMerges(r, b, y, 0);
  int prev_y = ys[n - 2];
  for (int t = r->domIn[b]; t < r->domOut[b]; t++) {
    if (t >= r->domIn[y] && t < r->domOut[y]) { t = r->domOut[y] - 1; continue; }
    if (t >= r->domIn[prev_y] && t < r->domOut[prev_y]) { t = r->domOut[prev_y] - 1; continue; }
    int v = r->domOrder[t];
    const V2Block *bv = &r->fn->blocks[v];
    for (uint8_t k = 0; k < bv->nsucc; k++) {
      int w = bv->succ[k];
      if (!r2InDom(r, b, w) || r2InDom(r, y, w) || (r->fn->blocks[b].header && w == b)) return 0;
    }
  }
  return r2TailTo(r, prev_y, y, 0);
}
static void r2Tree(R2Ctx *r, int b, int tailPos);
static void r2Leave(R2Ctx *r, int target, int tailPos) {
  int k = r->nf - 1;
  while (k >= 0 && r->f[k].block != target) k--;
  if (k < 0) { e2Fail(r->e, "ramsey leave target %d", target); return; }
  if (k == r->nf - 1) {
    if (r->f[k].noDo) {
      if (!tailPos) e2Fail(r->e, "ramsey noDo non-tail");
      return;
    }
    textAdd(r->e->out, "%s\n", r->f[k].loop ? "continue;" : "break;");
  } else {
    for (int j = k + 1; j < r->nf; j++) {
      if (r->f[j].noDo) { e2Fail(r->e, "ramsey noDo escaped"); return; }
      r->f[j].escaped = 1;
      if (j == k + 1) r->f[j].hitParent = 1;
      else r->f[j].escapedFurther = 1;
    }
    textAdd(r->e->out, "_rgo = %d; break;\n", r->f[k].id);
  }
}
static void r2After(R2Ctx *r, const R2Frame *popped) {
  if (!r->nf || !popped->escaped) return;
  const R2Frame *pf = &r->f[r->nf - 1];
  const char *act = pf->loop ? "continue;" : "break;";
  if (popped->hitParent && popped->escapedFurther)
    textAdd(r->e->out, "if (_rgo) { if (_rgo == %d) { _rgo = 0; %s } break; }\n", pf->id, act);
  else if (popped->hitParent)
    textAdd(r->e->out, "if (_rgo) { _rgo = 0; %s }\n", act);
  else
    textAdd(r->e->out, "if (_rgo) break;\n");
}
static void r2Edge(R2Ctx *r, int from, int to, int tailPos) {
  e2EmitPhiCopies(r->e, (uint32_t)from, (uint32_t)to);
  if (r->fn->blocks[to].rpo <= r->fn->blocks[from].rpo || r->merge[to]) r2Leave(r, to, tailPos);
  else r2Tree(r, to, tailPos);
}
static void r2Within(R2Ctx *r, int b, const int *ys, int n, int tailPos) {
  if (r->e->err) return;
  if (n > 0) {
    int y = ys[n - 1];
    int noDo = r2CanOmitDo(r, b, ys, n);
    r->f[r->nf++] = (R2Frame){0, y, ++r->nextId, noDo, 0, 0, 0};
    if (!noDo) textAdd(r->e->out, "do {\n");
    r2Within(r, b, ys, n - 1, noDo ? 1 : 0);
    R2Frame popped = r->f[--r->nf];
    if (!noDo) {
      textAdd(r->e->out, "} while (0);\n");
      r2After(r, &popped);
    } else if (popped.escaped) {
      e2Fail(r->e, "ramsey noDo escaped construct");
      return;
    }
    r2Tree(r, y, tailPos);
    return;
  }
  const V2Block *bk = &r->fn->blocks[b];
  e2EmitBlockInsts(r->e, bk);
  if (r->e->err || bk->ninst == 0u) return;
  const V2Inst *term = &r->fn->insts[bk->insts[bk->ninst - 1u]];
  if (term->kind == V2_OP_END) { textAdd(r->e->out, "END\n"); return; }
  if (term->kind == V2_OP_JUMP) { r2Edge(r, b, bk->succ[0], tailPos); return; }
  if (term->kind == V2_OP_BRANCH) {
    char cb[64];
    int prom = (r->e->promote_blk && r->e->promote_blk[b]);
    BddId m_bdd = BDD_TRUE;
    int act_idx = term->aux0 ? 1 : 0;
    if (prom) {
      V2Val cond_v = r->fn->args[term->arg_off];
      V2Val m_val = r->fn->args[r->fn->insts[r->fn->def_inst[cond_v]].arg_off];
      e2FmtVal(r->e, m_val, cb);
      m_bdd = (m_val < r->fn->nval && r->fn->val_bdd[m_val] != BDD_NONE) ? r->fn->val_bdd[m_val] : BDD_TRUE;
    } else {
      e2FmtVal(r->e, r->fn->args[term->arg_off], cb);
    }
    BddId prev_lp = r->e->lane_pred;
    int leaves[2];
    for (int k = 0; k < 2; k++) {
      const V2Block *tb = &r->fn->blocks[bk->succ[k]];
      leaves[k] = (tb->rpo <= bk->rpo || r->merge[bk->succ[k]]);
    }
    int first = (!leaves[0] && leaves[1]) ? 1 : 0;
    int inv = (int)(term->aux0 != 0u) ^ first;
    // Omit empty-tail arm if leaving directly to an enclosing noDo merge!
    if (tailPos && r->nf > 0 && r->f[r->nf - 1].noDo && leaves[first] && bk->succ[first] == r->f[r->nf - 1].block) {
      if (leaves[!first] && bk->succ[!first] == r->f[r->nf - 1].block) {
        // Both arms go straight to the same merge (emit phi copies under condition if needed)
        textAdd(r->e->out, "if (%s%s) {\n", inv ? "!" : "", cb);
        e2EmitPhiCopies(r->e, (uint32_t)b, (uint32_t)bk->succ[first]);
        textAdd(r->e->out, "} else {\n");
        e2EmitPhiCopies(r->e, (uint32_t)b, (uint32_t)bk->succ[!first]);
        textAdd(r->e->out, "}\n");
        return;
      }
      textAdd(r->e->out, "if (%s%s) {\n", !inv ? "!" : "", cb);
      r->ifDepth++;
      if (prom && (!first) == act_idx) r->e->lane_pred = bddAnd(&r->e->fn->bdd, prev_lp, m_bdd);
      r2Edge(r, b, bk->succ[!first], 1);
      r->e->lane_pred = prev_lp;
      r->ifDepth--;
      textAdd(r->e->out, "} else {\n");
      e2EmitPhiCopies(r->e, (uint32_t)b, (uint32_t)bk->succ[first]);
      textAdd(r->e->out, "}\n");
      return;
    }
    textAdd(r->e->out, "if (%s%s) {\n", inv ? "!" : "", cb);
    if (leaves[first]) {
      r->ifDepth++;
      if (prom && first == act_idx) r->e->lane_pred = bddAnd(&r->e->fn->bdd, prev_lp, m_bdd);
      r2Edge(r, b, bk->succ[first], 0);
      r->e->lane_pred = prev_lp;
      r->ifDepth--;
      textAdd(r->e->out, "}\n");
      if (prom && (!first) == act_idx) r->e->lane_pred = bddAnd(&r->e->fn->bdd, prev_lp, m_bdd);
      r2Edge(r, b, bk->succ[!first], tailPos);
      r->e->lane_pred = prev_lp;
    } else {
      r->ifDepth++;
      if (prom && first == act_idx) r->e->lane_pred = bddAnd(&r->e->fn->bdd, prev_lp, m_bdd);
      r2Edge(r, b, bk->succ[first], tailPos);
      r->e->lane_pred = prev_lp;
      textAdd(r->e->out, "} else {\n");
      if (prom && (!first) == act_idx) r->e->lane_pred = bddAnd(&r->e->fn->bdd, prev_lp, m_bdd);
      r2Edge(r, b, bk->succ[!first], tailPos);
      r->e->lane_pred = prev_lp;
      r->ifDepth--;
      textAdd(r->e->out, "}\n");
    }
  }
}
static void r2Tree(R2Ctx *r, int b, int tailPos) {
  if (r->e->err) return;
  int n = 0;
  for (int y = r->mHead[b]; y >= 0; y = r->mNext[y]) n++;
  int *ys = n ? (int *)malloc((size_t)n * sizeof *ys) : NULL;
  if (n && !ys) { e2Fail(r->e, "ramsey oom"); return; }
  int idx = 0;
  for (int y = r->mHead[b]; y >= 0; y = r->mNext[y]) ys[idx++] = y;
  if (r->fn->blocks[b].header) {
    r->f[r->nf++] = (R2Frame){1, b, ++r->nextId, 0, 0, 0, 0};
    textAdd(r->e->out, "for (;;) {\n");
    r2Within(r, b, ys, n, 0);
    textAdd(r->e->out, "}\n");
    R2Frame popped = r->f[--r->nf];
    r2After(r, &popped);
  } else {
    r2Within(r, b, ys, n, tailPos);
  }
  free(ys);
}
static void e2EmitRamsey(Emit2 *e) {
  const V2Func *fn = e->fn;
  uint32_t nb = fn->nblock;
  R2Ctx r = {0};
  r.e = e; r.fn = fn;
  r.f = (R2Frame *)calloc((size_t)(2u * nb + 4u), sizeof *r.f);
  r.merge = (uint8_t *)calloc(nb ? nb : 1u, 1u);
  r.domIn = (int32_t *)malloc((size_t)(nb ? nb : 1u) * sizeof *r.domIn);
  r.domOut = (int32_t *)malloc((size_t)(nb ? nb : 1u) * sizeof *r.domOut);
  r.domOrder = (int32_t *)malloc((size_t)(nb ? nb : 1u) * sizeof *r.domOrder);
  r.mergeLast = (int32_t *)malloc((size_t)(nb ? nb : 1u) * sizeof *r.mergeLast);
  r.mHead = (int32_t *)malloc((size_t)(nb ? nb : 1u) * sizeof *r.mHead);
  r.mNext = (int32_t *)malloc((size_t)(nb ? nb : 1u) * sizeof *r.mNext);
  int32_t *dHead = (int32_t *)malloc((size_t)(nb ? nb : 1u) * sizeof *dHead);
  int32_t *dNext = (int32_t *)malloc((size_t)(nb ? nb : 1u) * sizeof *dNext);
  int32_t *stkN = (int32_t *)malloc((size_t)(nb + 2u) * sizeof *stkN);
  int32_t *stkC = (int32_t *)malloc((size_t)(nb + 2u) * sizeof *stkC);
  if (!r.f || !r.merge || !r.domIn || !r.domOut || !r.domOrder || !r.mergeLast ||
      !r.mHead || !r.mNext || !dHead || !dNext || !stkN || !stkC) {
    free(r.f); free(r.merge); free(r.domIn); free(r.domOut); free(r.domOrder); free(r.mergeLast);
    free(r.mHead); free(r.mNext); free(dHead); free(dNext); free(stkN); free(stkC);
    e2Fail(e, "ramsey alloc");
    return;
  }
  for (uint32_t i = 0; i < nb; i++) {
    r.domIn[i] = r.domOut[i] = r.mergeLast[i] = r.mHead[i] = r.mNext[i] = dHead[i] = dNext[i] = -1;
    const V2Block *bk = &fn->blocks[i];
    if (!bk->reachable) continue;
    int fwd = 0;
    for (uint32_t k = 0; k < bk->npred; k++) if (fn->blocks[bk->preds[k]].rpo < bk->rpo) fwd++;
    if (fwd > 1) r.merge[i] = 1u;
  }
  // Build dom tree & merge-child lists sorted by RPO ascending (insert in reverse RPO order!)
  for (int ri = (int)fn->nrpo - 1; ri >= 1; ri--) {
    int u = (int)fn->rpo[ri], d = fn->blocks[u].idom;
    if (d >= 0 && d != u) {
      dNext[u] = dHead[d]; dHead[d] = u;
      if (r.merge[u]) {
        if (r.mergeLast[d] < 0) r.mergeLast[d] = u;
        r.mNext[u] = r.mHead[d]; r.mHead[d] = u;
      }
    }
  }
  int timer = 0, sp = 0;
  if (fn->nrpo > 0u) {
    int root = (int)fn->rpo[0];
    r.domIn[root] = timer; r.domOrder[timer++] = root;
    stkN[sp] = root; stkC[sp] = dHead[root]; sp++;
    while (sp > 0) {
      int ch = stkC[sp - 1];
      if (ch >= 0) {
        stkC[sp - 1] = dNext[ch];
        r.domIn[ch] = timer; r.domOrder[timer++] = ch;
        stkN[sp] = ch; stkC[sp] = dHead[ch]; sp++;
      } else {
        r.domOut[stkN[--sp]] = timer;
      }
    }
  }
  free(dHead); free(dNext); free(stkN); free(stkC);
  textAdd(e->out, "int _rgo = 0;\n");
  r2Tree(&r, 0, 0);
  free(r.f); free(r.merge); free(r.domIn); free(r.domOut); free(r.domOrder); free(r.mergeLast);
  free(r.mHead); free(r.mNext);
}

static void e2EmitSwitch(Emit2 *e) {
  textAdd(e->out, "uint _go = 0u;\nfor (;;) {\nswitch (_go) {\n");
  for (uint32_t ri = 0; ri < e->fn->nrpo && !e->err; ri++) {
    uint32_t b = e->fn->rpo[ri];
    const V2Block *bk = &e->fn->blocks[b];
    textAdd(e->out, "case %uu: {\n", b);
    e2EmitBlockInsts(e, bk);
    if (bk->ninst > 0u) {
      const V2Inst *term = &e->fn->insts[bk->insts[bk->ninst - 1u]];
      if (term->kind == V2_OP_END) {
        textAdd(e->out, "END\n");
      } else if (term->kind == V2_OP_JUMP) {
        e2EmitPhiCopies(e, b, (uint32_t)bk->succ[0]);
        textAdd(e->out, "_go = %uu; break;\n", (uint32_t)bk->succ[0]);
      } else if (term->kind == V2_OP_BRANCH) {
        char cb[64]; e2FmtVal(e, e->fn->args[term->arg_off], cb);
        textAdd(e->out, "if (%s%s) { ", term->aux0 ? "!" : "", cb);
        e2EmitPhiCopies(e, b, (uint32_t)bk->succ[0]);
        textAdd(e->out, "_go = %uu; } else { ", (uint32_t)bk->succ[0]);
        e2EmitPhiCopies(e, b, (uint32_t)bk->succ[1]);
        textAdd(e->out, "_go = %uu; } break;\n", (uint32_t)bk->succ[1]);
      }
    }
    textAdd(e->out, "}\n");
  }
  textAdd(e->out, "default: END\n}\n}\n");
}

// Compute init expression for entry V2_OP_PARAM
static void e2EmitParamInit(Emit2 *e, const V2Inst *in) {
  const gpuProgram *p = e->c->p;
  char dn[64];
  e2FmtVal(e, in->dst, dn);
  unsigned reg = in->reg;
  int is_v = (reg >= 256u);
  unsigned rnum = is_v ? (reg - 256u) : reg;
  for (uint32_t k = 0; k < p->ninit; k++) {
    const gpuInit *gi = &p->init[k];
    if ((gi->vgpr != 0) != is_v) continue;
    if (rnum < gi->reg || rnum >= gi->reg + gi->count) continue;
    unsigned off = rnum - gi->reg;
    unsigned x = gi->index + off;
    if (!is_v && gi->kind == GPU_IN_USER) {
      textAdd(e->out, "%s = ((constant uint *)env.user)[%u];\n", dn, x);
      return;
    }
    if (gi->kind == GPU_IN_CONST) {
      textAdd(e->out, "%s = 0x%xu;\n", dn, gi->index);
      return;
    }
    if (p->stage == GPU_VERTEX) {
      if (gi->kind == GPU_IN_VERTEX_ID) { textAdd(e->out, "%s = vertex_;\n", dn); return; }
      if (gi->kind == GPU_IN_INSTANCE_ID) { textAdd(e->out, "%s = instance_;\n", dn); return; }
      textAdd(e->out, "%s = 0u;\n", dn);
      return;
    }
    if (p->stage == GPU_MESH) {
      if (gi->kind == GPU_IN_MERGED_WAVE) {
        textAdd(e->out, "%s = %s;\n", dn, e->fn->wave64 ? "((sg_ >> 1) << 24)" : "(sg_ << 24)");
        return;
      }
      if (gi->kind == GPU_IN_VERTEX_ID) {
        if (!x) { e2Fail(e, "mesh vertex_id x=0"); return; }
        textAdd(e->out, "%s = g_number(group_, groups_, env) * %uu;\n", dn, x);
        return;
      }
      textAdd(e->out, "%s = 0u;\n", dn);
      return;
    }
    if (p->stage == GPU_PIXEL) {
      if (gi->kind == GPU_IN_BARY) {
        textAdd(e->out, "%s = as_type<uint>(%s);\n", dn, pixelBaryValue(gi->index, off));
        return;
      }
      if (gi->kind == GPU_IN_POS) {
        if (x == 3u) textAdd(e->out, "%s = as_type<uint>(1.0f / pos_.w);\n", dn);
        else textAdd(e->out, "%s = as_type<uint>(pos_.%c);\n", dn, "xyz"[x % 3u]);
        return;
      }
      if (gi->kind == GPU_IN_FRONT) { textAdd(e->out, "%s = front_ ? ~0u : 0u;\n", dn); return; }
      if (gi->kind == GPU_IN_COVERAGE) { textAdd(e->out, "%s = %s;\n", dn, (p->flags & GPU_F_STIPPLE) ? "(covered_ ? mask_ : 0u)" : "mask_"); return; }
      if (gi->kind == GPU_IN_POS_FIXED) { textAdd(e->out, "%s = uint(pos_.x) | (uint(pos_.y) << 16);\n", dn); return; }
      textAdd(e->out, "%s = 0u;\n", dn);
      return;
    } else if (p->stage == GPU_COMPUTE) {
      unsigned g0 = p->group[0] ? p->group[0] : 1u, g1 = p->group[1] ? p->group[1] : 1u;
      if (gi->kind == GPU_IN_GROUP_ID) {
        if ((x % 3u) == 2u && e->c->tg64 && e->c->waveSplit > 1u)
          textAdd(e->out, "%s = gz_ + env.group_base[2];\n", dn);
        else
          textAdd(e->out, "%s = group_.%c + env.group_base[%u];\n", dn, "xyz"[x % 3u], x % 3u);
        return;
      }
      if (gi->kind == GPU_IN_GROUP_INFO) {
        unsigned prod = g0 * g1 * (p->group[2] ? p->group[2] : 1u);
        if (e->c->tg64 && e->c->waveSplit > 1u)
          textAdd(e->out, "%s = %uu | (sub_w_ == 0u ? 0x80000000u : 0u);\n", dn, (prod + 63u) / 64u);
        else if (e->fn->wave64)
          textAdd(e->out, "%s = %uu | (sg_ < 2u ? 0x80000000u : 0u);\n", dn, (prod + 63u) / 64u);
        else
          textAdd(e->out, "%s = %uu | (sg_ < 1u ? 0x80000000u : 0u);\n", dn, (prod + 31u) / 32u);
        return;
      }
      if (gi->kind == GPU_IN_LOCAL_ID) {
        textAdd(e->out, "%s = ", dn);
        e2EmitPlace(e->out, e->c, e->fn->uses_quads, "index_", x);
        textAdd(e->out, ";\n");
        return;
      }
      if (gi->kind == GPU_IN_LOCAL_ID_PACKED) {
        textAdd(e->out, "%s = ", dn);
        e2EmitPlace(e->out, e->c, e->fn->uses_quads, "index_", 0u);
        textAdd(e->out, " | (");
        e2EmitPlace(e->out, e->c, e->fn->uses_quads, "index_", 1u);
        textAdd(e->out, " << 10) | (");
        e2EmitPlace(e->out, e->c, e->fn->uses_quads, "index_", 2u);
        textAdd(e->out, " << 20);\n");
        return;
      }
    }
  }
  textAdd(e->out, "%s = 0u;\n", dn);
}

typedef struct { V2Val v; uint32_t s, e; } E2Iv;
static int e2CmpIv(const void *a, const void *b) {
  const E2Iv *x = (const E2Iv *)a, *y = (const E2Iv *)b;
  if (x->s != y->s) return x->s < y->s ? -1 : 1;
  if (x->e != y->e) return x->e < y->e ? -1 : 1;
  return x->v < y->v ? -1 : x->v > y->v ? 1 : 0;
}

// Exact bitvector-liveness interference graph coloring for irreducible (switch-dispatched) CFGs!
// Prevents 1,000+ uncolored top-of-function SSA variables from becoming 1,000+ loop-header PHIs
// across `for (;;) switch (_go)` (which caused catastrophic AGX register spills on wl=730 & wl=738).
static inline int e2InstSkipsArgs(const V2Inst *in, const uint32_t *val_nb_slot, uint32_t nv) {
  if (!val_nb_slot || in->dst >= nv || val_nb_slot[in->dst] == UINT32_MAX) return 0;
  return in->kind == V2_OP_LOAD_CB || in->kind == V2_OP_RESOLVE_VIEW || in->kind == V2_OP_RESOLVE_SAMP;
}

static uint32_t *e2ColorSlotsIrred(const V2Func *fn, const uint8_t *hoist, const uint8_t *elide_inst,
                                   const uint32_t *val_nb_slot, uint32_t nslots_out[7]) {
  for (int c = 0; c < 7; c++) nslots_out[c] = 0u;
  uint32_t nb = fn->nblock, nv = fn->nval;
  if (nb == 0u || nv == 0u || fn->nrpo == 0u) return NULL;

  uint32_t *val_to_h = (uint32_t *)malloc((size_t)nv * sizeof *val_to_h);
  V2Val *hvals = (V2Val *)malloc((size_t)nv * sizeof *hvals);
  uint32_t *val_slot = (uint32_t *)malloc((size_t)nv * sizeof *val_slot);
  if (!val_to_h || !hvals || !val_slot) {
    free(val_to_h); free(hvals); free(val_slot);
    return NULL;
  }
  for (uint32_t v = 0; v < nv; v++) { val_to_h[v] = UINT32_MAX; val_slot[v] = UINT32_MAX; }

  uint32_t nh = 0u;
  for (uint32_t v = 0; v < nv; v++) {
    if (!hoist[v]) continue;
    uint32_t di_id = fn->def_inst[v];
    const V2Inst *di = &fn->insts[di_id];
    if ((di->flags & V2_F_DEAD) || (elide_inst && elide_inst[di_id]) || di->kind == V2_OP_CONST) continue;
    val_to_h[v] = nh;
    hvals[nh++] = v;
  }
  if (nh == 0u || nh > 8192u) {
    free(val_to_h); free(hvals);
    if (nh == 0u) return val_slot;
    free(val_slot);
    return NULL;
  }

  uint32_t nw = (nh + 63u) / 64u;
  uint64_t *blk_use  = (uint64_t *)calloc((size_t)nb * nw, sizeof *blk_use);
  uint64_t *blk_def  = (uint64_t *)calloc((size_t)nb * nw, sizeof *blk_def);
  uint64_t *live_in  = (uint64_t *)calloc((size_t)nb * nw, sizeof *live_in);
  uint64_t *live_out = (uint64_t *)calloc((size_t)nb * nw, sizeof *live_out);
  uint64_t *tmp_bs   = (uint64_t *)malloc((size_t)nw * sizeof *tmp_bs);
  uint64_t *cur_bs   = (uint64_t *)malloc((size_t)nw * sizeof *cur_bs);
  uint64_t *adj      = (uint64_t *)calloc((size_t)nh * nw, sizeof *adj);
  if (!blk_use || !blk_def || !live_in || !live_out || !tmp_bs || !cur_bs || !adj) {
    free(blk_use); free(blk_def); free(live_in); free(live_out); free(tmp_bs); free(cur_bs); free(adj);
    free(val_to_h); free(hvals); free(val_slot);
    return NULL;
  }

#define BS_TEST(p, i) (((p)[(i) >> 6] >> ((i) & 63u)) & 1ull)
#define BS_SET(p, i)  ((p)[(i) >> 6] |= (1ull << ((i) & 63u)))
#define BS_CLR(p, i)  ((p)[(i) >> 6] &= ~(1ull << ((i) & 63u)))
#define NOTE_USE(use_p, def_p, vv) do { \
    V2Val _u = (vv); \
    if (_u < nv) { uint32_t _hi = val_to_h[_u]; if (_hi != UINT32_MAX && !BS_TEST(def_p, _hi)) BS_SET(use_p, _hi); } \
  } while (0)
#define ADD_LIVE(bs_p, vv) do { \
    V2Val _u = (vv); \
    if (_u < nv) { uint32_t _hi = val_to_h[_u]; if (_hi != UINT32_MAX) BS_SET(bs_p, _hi); } \
  } while (0)

  // 1. Per-block upward-exposed uses and defs (non-PARAM insts only; PARAMs live in virtual pre-entry -> block 0)
  for (uint32_t ri = 0; ri < fn->nrpo; ri++) {
    uint32_t b = fn->rpo[ri];
    const V2Block *bk = &fn->blocks[b];
    uint64_t *bu = &blk_use[(size_t)b * nw];
    uint64_t *bd = &blk_def[(size_t)b * nw];
    for (uint32_t k = 0; k < bk->ninst; k++) {
      uint32_t id = bk->insts[k];
      const V2Inst *in = &fn->insts[id];
      if ((in->flags & V2_F_DEAD) || (elide_inst && elide_inst[id]) || in->kind == V2_OP_PARAM) continue;
      if (!e2InstSkipsArgs(in, val_nb_slot, nv)) {
        for (uint32_t a = 0; a < in->nargs; a++) NOTE_USE(bu, bd, fn->args[in->arg_off + a]);
      }
      if (in->kind == V2_OP_IMG_OP && in->nargs >= 2u) {
        V2Val sv = fn->args[in->arg_off + 1u];
        if (sv < nv && (!val_nb_slot || val_nb_slot[sv] == UINT32_MAX)) {
          const V2Inst *si = &fn->insts[fn->def_inst[sv]];
          if (si->kind == V2_OP_RESOLVE_SAMP && si->nargs >= 3u) NOTE_USE(bu, bd, fn->args[si->arg_off + 2u]);
        }
      }
      if (in->kind == V2_OP_BRANCH && in->nargs >= 1u) {
        V2Val cv = fn->args[in->arg_off];
        if (cv < nv) {
          const V2Inst *ci = &fn->insts[fn->def_inst[cv]];
          if (ci->kind == V2_OP_ANY && ci->nargs >= 1u) NOTE_USE(bu, bd, fn->args[ci->arg_off]);
        }
      }
      if (in->dst < nv) {
        uint32_t hi = val_to_h[in->dst];
        if (hi != UINT32_MAX) BS_SET(bd, hi);
      }
    }
  }

  // 2. Exact backward dataflow liveness fixpoint (sound on arbitrary irreducible CFGs; fail-closed if non-convergent)
  int lv_max = (int)nb + 16;
  if (lv_max < 64) lv_max = 64;
  int lv_conv = 0;
  for (int iter = 0; iter < lv_max; iter++) {
    int ch = 0;
    for (int ri = (int)fn->nrpo - 1; ri >= 0; ri--) {
      uint32_t b = fn->rpo[ri];
      const V2Block *bk = &fn->blocks[b];
      memset(cur_bs, 0, (size_t)nw * sizeof *cur_bs);
      for (uint8_t si = 0; si < bk->nsucc; si++) {
        int32_t s = bk->succ[si];
        if (s < 0 || (uint32_t)s >= nb || !fn->blocks[s].reachable) continue;
        memcpy(tmp_bs, &live_in[(size_t)s * nw], (size_t)nw * sizeof *tmp_bs);
        const V2Block *sbk = &fn->blocks[s];
        for (uint32_t k = 0; k < sbk->nphi; k++) {
          const V2Inst *pi = &fn->insts[sbk->phis[k]];
          if (pi->flags & V2_F_DEAD) continue;
          if (pi->dst < nv) {
            uint32_t hd = val_to_h[pi->dst];
            if (hd != UINT32_MAX) BS_CLR(tmp_bs, hd);
          }
        }
        for (uint32_t k = 0; k < sbk->nphi; k++) {
          const V2Inst *pi = &fn->insts[sbk->phis[k]];
          if (pi->flags & V2_F_DEAD) continue;
          for (uint32_t a = 0; a < pi->nargs; a++) {
            if (fn->phi_blks[pi->arg_off + a] == b) { ADD_LIVE(tmp_bs, fn->args[pi->arg_off + a]); break; }
          }
        }
        for (uint32_t w = 0; w < nw; w++) cur_bs[w] |= tmp_bs[w];
      }
      uint64_t *lo = &live_out[(size_t)b * nw];
      uint64_t *li = &live_in[(size_t)b * nw];
      const uint64_t *bu = &blk_use[(size_t)b * nw];
      const uint64_t *bd = &blk_def[(size_t)b * nw];
      for (uint32_t w = 0; w < nw; w++) {
        lo[w] = cur_bs[w];
        uint64_t ni = bu[w] | (cur_bs[w] & ~bd[w]);
        if (ni != li[w]) { li[w] = ni; ch = 1; }
      }
    }
    if (!ch) { lv_conv = 1; break; }
  }
  if (!lv_conv) {
    free(blk_use); free(blk_def); free(live_in); free(live_out); free(tmp_bs); free(cur_bs); free(adj);
    free(val_to_h); free(hvals); free(val_slot);
    return NULL;
  }

  // 3. Build exact interference graph via word-wise OR over simultaneous-live sets & defs
  for (uint32_t ri = 0; ri < fn->nrpo; ri++) {
    uint32_t b = fn->rpo[ri];
    const V2Block *bk = &fn->blocks[b];
    // (a) Block entry: all live_in[b] U all PHI defs of b mutually interfere
    memcpy(tmp_bs, &live_in[(size_t)b * nw], (size_t)nw * sizeof *tmp_bs);
    for (uint32_t k = 0; k < bk->nphi; k++) {
      const V2Inst *pi = &fn->insts[bk->phis[k]];
      if (!(pi->flags & V2_F_DEAD) && pi->dst < nv) ADD_LIVE(tmp_bs, pi->dst);
    }
    for (uint32_t w = 0; w < nw; w++) {
      uint64_t m = tmp_bs[w];
      while (m) {
        uint32_t bit = (uint32_t)__builtin_ctzll(m);
        m &= m - 1ull;
        uint32_t u = (w << 6) | bit;
        uint64_t *au = &adj[(size_t)u * nw];
        for (uint32_t w2 = 0; w2 < nw; w2++) au[w2] |= tmp_bs[w2];
      }
    }
    // (b) Block exit: all live_out[b] mutually interfere
    const uint64_t *lo = &live_out[(size_t)b * nw];
    for (uint32_t w = 0; w < nw; w++) {
      uint64_t m = lo[w];
      while (m) {
        uint32_t bit = (uint32_t)__builtin_ctzll(m);
        m &= m - 1ull;
        uint32_t u = (w << 6) | bit;
        uint64_t *au = &adj[(size_t)u * nw];
        for (uint32_t w2 = 0; w2 < nw; w2++) au[w2] |= lo[w2];
      }
    }
    // (c) Backward walk through block instructions (non-PARAMs first, then block-0 PARAMs)
    memcpy(cur_bs, lo, (size_t)nw * sizeof *cur_bs);
    for (int pass = 0; pass < 2; pass++) {
      if (pass == 1 && b != 0u) continue;
      for (int k = (int)bk->ninst - 1; k >= 0; k--) {
        uint32_t id = bk->insts[k];
        const V2Inst *in = &fn->insts[id];
        if ((in->flags & V2_F_DEAD) || (elide_inst && elide_inst[id])) continue;
        if (pass == 0 && in->kind == V2_OP_PARAM) continue;
        if (pass == 1 && in->kind != V2_OP_PARAM) continue;
        if (in->dst < nv) {
          uint32_t hd = val_to_h[in->dst];
          if (hd != UINT32_MAX) {
            uint64_t *ad = &adj[(size_t)hd * nw];
            for (uint32_t w = 0; w < nw; w++) {
              uint64_t m = cur_bs[w];
              ad[w] |= m;
              while (m) {
                uint32_t bit = (uint32_t)__builtin_ctzll(m);
                m &= m - 1ull;
                uint32_t u = (w << 6) | bit;
                BS_SET(&adj[(size_t)u * nw], hd);
              }
            }
            BS_CLR(cur_bs, hd);
          }
        }
        if (!e2InstSkipsArgs(in, val_nb_slot, nv)) {
          for (uint32_t a = 0; a < in->nargs; a++) ADD_LIVE(cur_bs, fn->args[in->arg_off + a]);
        }
        if (in->kind == V2_OP_IMG_OP && in->nargs >= 2u) {
          V2Val sv = fn->args[in->arg_off + 1u];
          if (sv < nv && (!val_nb_slot || val_nb_slot[sv] == UINT32_MAX)) {
            const V2Inst *si = &fn->insts[fn->def_inst[sv]];
            if (si->kind == V2_OP_RESOLVE_SAMP && si->nargs >= 3u) ADD_LIVE(cur_bs, fn->args[si->arg_off + 2u]);
          }
        }
        if (in->kind == V2_OP_BRANCH && in->nargs >= 1u) {
          V2Val cv = fn->args[in->arg_off];
          if (cv < nv) {
            const V2Inst *ci = &fn->insts[fn->def_inst[cv]];
            if (ci->kind == V2_OP_ANY && ci->nargs >= 1u) ADD_LIVE(cur_bs, fn->args[ci->arg_off]);
          }
        }
      }
    }
  }
  for (uint32_t u = 0; u < nh; u++) BS_CLR(&adj[(size_t)u * nw], u);

  // 4. Greedy graph coloring with PHI-arg coalescing & RDNA2 register-hint affinity
  uint32_t *h_slot = (uint32_t *)malloc((size_t)nh * sizeof *h_slot);
  uint32_t *used_mark = (uint32_t *)calloc((size_t)nh + 1u, sizeof *used_mark);
  uint16_t *slot_reg[7] = {0};
  uint32_t s_cap[7] = {0};
  if (!h_slot || !used_mark) {
    free(h_slot); free(used_mark);
    free(blk_use); free(blk_def); free(live_in); free(live_out); free(tmp_bs); free(cur_bs); free(adj);
    free(val_to_h); free(hvals); free(val_slot);
    return NULL;
  }
  for (uint32_t i = 0; i < nh; i++) h_slot[i] = UINT32_MAX;

  uint32_t mark = 0u;
  // Color PHIs & PARAMs first, then remaining hoisted values in SSA order
  for (int phase = 0; phase < 2; phase++) {
    for (uint32_t hi = 0; hi < nh; hi++) {
      V2Val v = hvals[hi];
      const V2Inst *di = &fn->insts[fn->def_inst[v]];
      int is_pp = (di->kind == V2_OP_PHI || di->kind == V2_OP_PARAM);
      if ((phase == 0) != is_pp) continue;
      unsigned cls = e2SlotClass(di);
      uint16_t reg = di->reg;
      mark++;
      const uint64_t *ah = &adj[(size_t)hi * nw];
      for (uint32_t w = 0; w < nw; w++) {
        uint64_t m = ah[w];
        while (m) {
          uint32_t bit = (uint32_t)__builtin_ctzll(m);
          m &= m - 1ull;
          uint32_t nb_h = (w << 6) | bit;
          uint32_t hs = h_slot[nb_h];
          if (hs != UINT32_MAX && (hs >> 24) == cls) {
            uint32_t idx = hs & 0xffffffu;
            if (idx < nh) used_mark[idx] = mark;
          }
        }
      }
      uint32_t pick = UINT32_MAX;
      // Preference 1: coalesce with an already-colored PHI incoming argument of the same class
      if (di->kind == V2_OP_PHI) {
        for (uint32_t a = 0; a < di->nargs; a++) {
          V2Val av = fn->args[di->arg_off + a];
          if (av < nv && val_to_h[av] != UINT32_MAX) {
            uint32_t ahs = h_slot[val_to_h[av]];
            if (ahs != UINT32_MAX && (ahs >> 24) == cls) {
              uint32_t idx = ahs & 0xffffffu;
              if (idx < nh && used_mark[idx] != mark) { pick = idx; break; }
            }
          }
        }
      }
      // Preference 2: reuse a non-conflicting slot with the same guest RDNA2 register hint
      if (pick == UINT32_MAX) {
        for (uint32_t s = 0; s < nslots_out[cls]; s++) {
          if (slot_reg[cls][s] == reg && used_mark[s] != mark) { pick = s; break; }
        }
      }
      // Preference 3: lowest-index non-conflicting slot in this class
      if (pick == UINT32_MAX) {
        for (uint32_t s = 0; s < nslots_out[cls]; s++) {
          if (used_mark[s] != mark) { pick = s; break; }
        }
      }
      if (pick == UINT32_MAX) {
        if (nslots_out[cls] >= s_cap[cls]) {
          uint32_t nc = s_cap[cls] ? s_cap[cls] * 2u : 64u;
          uint16_t *nr = (uint16_t *)realloc(slot_reg[cls], (size_t)nc * sizeof *nr);
          if (!nr) {
            for (int c = 0; c < 7; c++) free(slot_reg[c]);
            free(h_slot); free(used_mark);
            free(blk_use); free(blk_def); free(live_in); free(live_out); free(tmp_bs); free(cur_bs); free(adj);
            free(val_to_h); free(hvals); free(val_slot);
            return NULL;
          }
          slot_reg[cls] = nr; s_cap[cls] = nc;
        }
        pick = nslots_out[cls]++;
        slot_reg[cls][pick] = reg;
      }
      h_slot[hi] = ((uint32_t)cls << 24) | pick;
      val_slot[v] = h_slot[hi];
    }
  }

#undef BS_TEST
#undef BS_SET
#undef BS_CLR
#undef NOTE_USE
#undef ADD_LIVE
  for (int c = 0; c < 7; c++) free(slot_reg[c]);
  free(h_slot); free(used_mark);
  free(blk_use); free(blk_def); free(live_in); free(live_out); free(tmp_bs); free(cur_bs); free(adj);
  free(val_to_h); free(hvals);
  return val_slot;
}

// Conservative RPO linear-scan out-of-SSA slot coloring for ALL non-const SSA values!
// Collapses 80,000+ Clang local allocas on giant32x1 down to ~220 typed slots & eliminates >90% of phi copies!
static uint32_t *e2ColorSlots(const V2Func *fn, const uint8_t *hoist, const uint8_t *elide_inst,
                              const uint32_t *val_nb_slot, uint32_t nslots_out[7]) {
  for (int c = 0; c < 7; c++) nslots_out[c] = 0u;
  if (!fn->reducible) return e2ColorSlotsIrred(fn, hoist, elide_inst, val_nb_slot, nslots_out);
  if (fn->nval == 0u || fn->nrpo == 0u) return NULL;
  uint32_t nb = fn->nblock, ni = fn->ninst, nv = fn->nval;
  uint32_t *blk_s = (uint32_t *)calloc(nb, sizeof *blk_s);
  uint32_t *blk_e = (uint32_t *)calloc(nb, sizeof *blk_e);
  uint32_t *inst_p = (uint32_t *)calloc(ni ? ni : 1u, sizeof *inst_p);
  uint32_t *iv_s = (uint32_t *)malloc((size_t)nv * sizeof *iv_s);
  uint32_t *iv_e = (uint32_t *)calloc(nv, sizeof *iv_e);
  uint32_t *val_slot = (uint32_t *)malloc((size_t)nv * sizeof *val_slot);
  if (!blk_s || !blk_e || !inst_p || !iv_s || !iv_e || !val_slot) {
    free(blk_s); free(blk_e); free(inst_p); free(iv_s); free(iv_e); free(val_slot);
    return NULL;
  }
  for (uint32_t v = 0; v < nv; v++) { iv_s[v] = UINT32_MAX; val_slot[v] = UINT32_MAX; }

  uint32_t pos = 1u; // 0 is reserved for entry PARAMs
  for (uint32_t ri = 0; ri < fn->nrpo; ri++) {
    uint32_t b = fn->rpo[ri];
    const V2Block *bk = &fn->blocks[b];
    blk_s[b] = pos++;
    for (uint32_t k = 0; k < bk->ninst; k++) {
      uint32_t id = bk->insts[k];
      if (!(fn->insts[id].flags & V2_F_DEAD) && !(elide_inst && elide_inst[id])) inst_p[id] = pos++;
    }
    blk_e[b] = pos++;
  }

  for (uint32_t ri = 0; ri < fn->nrpo; ri++) {
    uint32_t b = fn->rpo[ri];
    const V2Block *bk = &fn->blocks[b];
    for (uint32_t k = 0; k < bk->nphi; k++) {
      const V2Inst *in = &fn->insts[bk->phis[k]];
      if (in->flags & V2_F_DEAD) continue;
      if (in->dst < nv) {
        iv_s[in->dst] = blk_s[b];
        if (blk_s[b] > iv_e[in->dst]) iv_e[in->dst] = blk_s[b];
      }
      for (uint32_t a = 0; a < in->nargs; a++) {
        V2Val av = fn->args[in->arg_off + a];
        uint32_t pb = fn->phi_blks[in->arg_off + a];
        if (av < nv && pb < nb && blk_e[pb] > iv_e[av]) iv_e[av] = blk_e[pb];
      }
    }
    for (uint32_t k = 0; k < bk->ninst; k++) {
      uint32_t id = bk->insts[k];
      const V2Inst *in = &fn->insts[id];
      if ((in->flags & V2_F_DEAD) || (elide_inst && elide_inst[id])) continue;
      uint32_t p = (in->kind == V2_OP_PARAM) ? 0u : inst_p[id];
      if (in->dst < nv && in->kind != V2_OP_CONST) {
        iv_s[in->dst] = p;
        if (p > iv_e[in->dst]) iv_e[in->dst] = p;
      }
      if (!e2InstSkipsArgs(in, val_nb_slot, nv)) {
        for (uint32_t a = 0; a < in->nargs; a++) {
          V2Val av = fn->args[in->arg_off + a];
          if (av < nv && p > iv_e[av]) iv_e[av] = p;
        }
      }
      // Indirect uses during emission: IMG_OP reads RESOLVE_SAMP args[2]; BRANCH reads ANY args[0]
      if (in->kind == V2_OP_IMG_OP && in->nargs >= 2u) {
        V2Val sv = fn->args[in->arg_off + 1u];
        if (sv < nv && (!val_nb_slot || val_nb_slot[sv] == UINT32_MAX)) {
          const V2Inst *si = &fn->insts[fn->def_inst[sv]];
          if (si->kind == V2_OP_RESOLVE_SAMP && si->nargs >= 3u) {
            V2Val w2v = fn->args[si->arg_off + 2u];
            if (w2v < nv && p > iv_e[w2v]) iv_e[w2v] = p;
          }
        }
      }
      if (in->kind == V2_OP_BRANCH && in->nargs >= 1u) {
        V2Val cv = fn->args[in->arg_off];
        if (cv < nv) {
          const V2Inst *ci = &fn->insts[fn->def_inst[cv]];
          if (ci->kind == V2_OP_ANY && ci->nargs >= 1u) {
            V2Val mv = fn->args[ci->arg_off];
            if (mv < nv && p > iv_e[mv]) iv_e[mv] = p;
          }
        }
      }
    }
  }

  // Collect all live non-const vals and extend cross-block (hoist) vals across CFG backedges
  uint32_t *be_hs = NULL, *be_pe = NULL;
  uint32_t nbe = 0u, cap_be = 0u;
  for (uint32_t ri = 0; ri < fn->nrpo; ri++) {
    uint32_t b = fn->rpo[ri];
    const V2Block *bk = &fn->blocks[b];
    for (uint8_t s = 0; s < bk->nsucc; s++) {
      int32_t h = bk->succ[s];
      if (h >= 0 && (uint32_t)h < nb && fn->blocks[h].rpo <= bk->rpo) {
        if (nbe >= cap_be) {
          cap_be = cap_be ? cap_be * 2u : 32u;
          be_hs = (uint32_t *)realloc(be_hs, (size_t)cap_be * sizeof *be_hs);
          be_pe = (uint32_t *)realloc(be_pe, (size_t)cap_be * sizeof *be_pe);
        }
        if (be_hs && be_pe) { be_hs[nbe] = blk_s[h]; be_pe[nbe] = blk_e[b]; nbe++; }
      }
    }
  }
  uint32_t nh = 0u;
  for (uint32_t v = 0; v < nv; v++) if (iv_s[v] != UINT32_MAX) nh++;
  E2Iv *ivs = nh ? (E2Iv *)malloc((size_t)nh * sizeof *ivs) : NULL;
  if (nh && !ivs) {
    free(blk_s); free(blk_e); free(inst_p); free(iv_s); free(iv_e); free(val_slot); free(be_hs); free(be_pe);
    return NULL;
  }
  if (nbe > 0u && be_hs && be_pe) {
    uint32_t be_max = nbe + 16u;
    if (be_max < 32u) be_max = 32u;
    int be_conv = 0;
    for (uint32_t iter = 0; iter < be_max; iter++) {
      int ch = 0;
      for (uint32_t v = 0; v < nv; v++) {
        if (!hoist[v] || iv_s[v] == UINT32_MAX) continue;
        uint32_t vs = iv_s[v], ve = iv_e[v];
        for (uint32_t k = 0; k < nbe; k++) {
          if (vs < be_hs[k] && ve >= be_hs[k] && be_pe[k] > ve) { ve = be_pe[k]; ch = 1; }
        }
        iv_e[v] = ve;
      }
      if (!ch) { be_conv = 1; break; }
    }
    if (!be_conv) {
      free(be_hs); free(be_pe); free(ivs);
      free(blk_s); free(blk_e); free(inst_p); free(iv_s); free(iv_e); free(val_slot);
      return NULL;
    }
  }
  free(be_hs); free(be_pe);
  uint32_t idx = 0u;
  for (uint32_t v = 0; v < nv; v++) if (iv_s[v] != UINT32_MAX) ivs[idx++] = (E2Iv){ v, iv_s[v], iv_e[v] };
  qsort(ivs, nh, sizeof *ivs, e2CmpIv);

  uint32_t *s_end[7] = {0}, s_cap[7] = {0};
  uint16_t *s_reg[7] = {0};
  for (uint32_t i = 0; i < nh; i++) {
    V2Val v = ivs[i].v;
    uint32_t vs = ivs[i].s, ve = ivs[i].e;
    const V2Inst *di = &fn->insts[fn->def_inst[v]];
    unsigned cls = e2SlotClass(di);
    uint16_t reg = di->reg;
    uint32_t pick = UINT32_MAX;
    // Pass 1: prefer reusing a free slot with the exact same guest RDNA2 register hint (coalesces PHIs!)
    for (uint32_t s = 0; s < nslots_out[cls]; s++) {
      if (s_reg[cls][s] == reg && s_end[cls][s] < vs) { pick = s; break; }
    }
    // Pass 2: any strictly non-overlapping free slot
    if (pick == UINT32_MAX) {
      for (uint32_t s = 0; s < nslots_out[cls]; s++) {
        if (s_end[cls][s] < vs) { pick = s; break; }
      }
    }
    if (pick == UINT32_MAX) {
      if (nslots_out[cls] >= s_cap[cls]) {
        uint32_t nc = s_cap[cls] ? s_cap[cls] * 2u : 64u;
        uint32_t *ne = (uint32_t *)realloc(s_end[cls], (size_t)nc * sizeof *ne);
        uint16_t *nr = (uint16_t *)realloc(s_reg[cls], (size_t)nc * sizeof *nr);
        if (!ne || !nr) {
          free(ne ? ne : s_end[cls]); free(nr ? nr : s_reg[cls]);
          for (int c = 0; c < 7; c++) if ((unsigned)c != cls) { free(s_end[c]); free(s_reg[c]); }
          free(ivs); free(blk_s); free(blk_e); free(inst_p); free(iv_s); free(iv_e); free(val_slot);
          return NULL;
        }
        s_end[cls] = ne; s_reg[cls] = nr; s_cap[cls] = nc;
      }
      pick = nslots_out[cls]++;
    }
    s_end[cls][pick] = ve;
    s_reg[cls][pick] = reg;
    val_slot[v] = ((uint32_t)cls << 24) | pick;
  }
  for (int c = 0; c < 7; c++) { free(s_end[c]); free(s_reg[c]); }
  free(ivs); free(blk_s); free(blk_e); free(inst_p); free(iv_s); free(iv_e);
  return val_slot;
}

// R86-61 Opt3 (XNATIVE_GPUC_LATE_IP): late interpolation-plane placement.
//
// Each plane is `A = in_.aN.c; X = dfdx(A); Y = dfdy(A)` plus pure float math on
// stage_in values, so its value depends only on which quad lanes are alive when the
// dfdx/dfdy execute. At the fragment function's top level (brace depth of the entry
// point), every lane that entered the function is active unless it already left
// through `END`/`return`/`discard_fragment`: if/else and loops opened earlier at top
// level have closed and reconverged (KILL only writes `valid_`; the lane keeps running).
// So a plane whose first use comes before the first lane exit or side-effecting
// instruction (`/*R61HZ*/`, conservative: stores/atomics/kills/exports/barriers) moves to
// the start of the top-level statement containing that use; any other plane stays at entry.
// Anchors are only line starts at brace and paren depth 0 that follow `;`, `{` or `}`
// and do not continue a statement (`else`, `while`). Otherwise the plane stays at entry.
// The emitted text is identical to pixelBaryPlanes when no plane moves.
static int lipIdent(char ch) { return isalnum((unsigned char)ch) || ch == '_'; }
static int lipCmpIns(const void *a, const void *b) {
  const uint64_t *x = a, *y = b;
  return x[0] < y[0] ? -1 : x[0] > y[0] ? 1 : x[1] < y[1] ? -1 : x[1] > y[1] ? 1 : 0;
}
int gpuc2LateIpSplice(Text *t, size_t at, const uint8_t planes[32], const uint32_t modes[32], unsigned *n_planes) {
  static const char hz[] = "/*R61HZ*/";
  const size_t hzn = sizeof hz - 1u;
  if (n_planes) *n_planes = 0u;
  if (!t || !t->p || at > t->n) return -1;
  const char *s = t->p;
  size_t n = t->n, H = n, nanc = 0, canc = 64;
  size_t *anc = (size_t *)malloc(canc * sizeof *anc);
  if (!anc) return -1;
  int depth = 0, par = 0, bad = 0;
  char prev = ';';
  for (size_t i = at; i < n;) {
    if ((i == at || s[i - 1] == '\n') && depth == 0 && par == 0 && i <= H && (prev == ';' || prev == '{' || prev == '}')) {
      size_t j = i;
      while (j < n && (s[j] == ' ' || s[j] == '\t')) j++;
      int cont = (!strncmp(s + j, "else", 4) && !lipIdent(s[j + 4])) || (!strncmp(s + j, "while", 5) && !lipIdent(s[j + 5]));
      if (!cont && s[j] != '\n' && s[j] != '#') {
        if (nanc == canc) {
          size_t *na = (size_t *)realloc(anc, 2 * canc * sizeof *anc);
          if (!na) { bad = 1; break; }
          anc = na; canc *= 2;
        }
        anc[nanc++] = i;
      }
    }
    if (!strncmp(s + i, hz, hzn)) { if (i < H) H = i; i += hzn; continue; }
    if (s[i] == '/' && s[i + 1] == '/') { while (i < n && s[i] != '\n') i++; continue; }
    if (s[i] == '/' && s[i + 1] == '*') { const char *e = strstr(s + i + 2, "*/"); i = e ? (size_t)(e - s) + 2u : n; continue; }
    if (s[i] == '"' || s[i] == '\'') { bad = 1; break; }  // never emitted; refuse rather than mis-parse
    if ((isalpha((unsigned char)s[i]) || s[i] == '_') && (i == 0 || !lipIdent(s[i - 1]))) {
      size_t j = i;
      while (j < n && lipIdent(s[j])) j++;
      size_t w = j - i;
      if ((w == 3 && !strncmp(s + i, "END", 3)) || (w == 6 && !strncmp(s + i, "return", 6)) ||
          (w == 16 && !strncmp(s + i, "discard_fragment", 16))) { if (i < H) H = i; }
      prev = s[j - 1];
      i = j;
      continue;
    }
    char ch = s[i];
    if (ch == '{') depth++;
    else if (ch == '}') { if (--depth < 0) { bad = 1; break; } }
    else if (ch == '(') par++;
    else if (ch == ')') { if (--par < 0) { bad = 1; break; } }
    if (!isspace((unsigned char)ch)) prev = ch;
    i++;
  }
  if (bad || !nanc || anc[0] != at) { free(anc); return -1; }

  // Place each plane at the latest anchor <= min(first use, first hazard).
  uint64_t ins[32 * 4 + 2][3];
  unsigned nins = 0, moved = 0, seq = 0;
  size_t base_pos[2] = { SIZE_MAX, SIZE_MAX };
  uint64_t base_seq[2] = { 0, 0 };
  for (unsigned a = 0; a < 32; a++) if (planes[a]) {
    unsigned l = !!(modes[a] & 112u);
    for (unsigned k = 0; k < 4; k++) if (planes[a] & (1u << k)) {
      char nm[16];
      snprintf(nm, sizeof nm, "ip%u_%u", a, k);
      size_t nl = strlen(nm), U = n;
      for (const char *q = strstr(s + at, nm); q; q = strstr(q + 1, nm)) {
        size_t qi = (size_t)(q - s);
        if ((qi == 0 || !lipIdent(s[qi - 1])) && !lipIdent(s[qi + nl])) { U = qi; break; }
      }
      size_t pos = at;
      if (U < n && U <= H) {   // a lane exit / side effect before the first use keeps the plane at entry
        size_t lo = 0, hi = nanc;  // last anchor <= U
        while (hi - lo > 1) { size_t mid = (lo + hi) / 2; if (anc[mid] <= U) lo = mid; else hi = mid; }
        pos = anc[lo];
      }
      if (pos != at) moved++;
      ++seq;
      if (pos < base_pos[l]) { base_pos[l] = pos; base_seq[l] = 2u * seq; }
      ins[nins][0] = pos; ins[nins][1] = 2u * seq + 1u; ins[nins][2] = (uint64_t)(a * 4u + k) | ((uint64_t)l << 8);
      nins++;
    }
  }
  for (unsigned l = 0; l < 2; l++) if (base_pos[l] != SIZE_MAX) {
    ins[nins][0] = base_pos[l]; ins[nins][1] = base_seq[l]; ins[nins][2] = (1ull << 16) | l;
    nins++;
  }
  qsort(ins, nins, sizeof ins[0], lipCmpIns);
  free(anc);

  Text o = {0};
  textAdd(&o, "%.*s", (int)at, s);
  size_t i = at;
  for (unsigned x = 0; x <= nins; x++) {
    size_t stop = x < nins ? (size_t)ins[x][0] : n;
    while (i < stop) {
      const char *m = strstr(s + i, hz);
      size_t mi = m ? (size_t)(m - s) : n;
      size_t e = mi < stop ? mi : stop;
      if (e > i) textAdd(&o, "%.*s", (int)(e - i), s + i);
      i = e;
      if (mi == i && i < stop) i += hzn;
    }
    if (x < nins) {
      if (ins[x][2] >> 16) pixelBaryBase(&o, (unsigned)(ins[x][2] & 1u));
      else pixelBaryPlane(&o, (unsigned)(ins[x][2] & 255u) / 4u, (unsigned)(ins[x][2] & 3u), (unsigned)((ins[x][2] >> 8) & 1u));
    }
  }
  free(t->p);
  *t = o;
  if (n_planes) *n_planes = nins;
  return (int)moved;
}

int gpuc2EmitBound(V2Func *fn, const BindPlan *bp, const VariantProof *vp,
                   Text *out, gpuReflect *r, char why[160]) {
  const C *c = fn->c;
  const gpuProgram *p = c->p;
  memset(r, 0, sizeof *r);
  size_t lip_at = SIZE_MAX;   // R86-61 Opt3: text offset of the deferred plane block
  uint8_t lip_planes[32] = {0};

  int bound_on = (bp != NULL && vp != NULL && vp->enabled && bp->nslots > 0u);
  uint32_t *val_nb_slot = NULL;
  uint8_t  *elide_inst  = NULL;
  uint32_t  n_elided    = 0u;
  if (bound_on) {
    val_nb_slot = (uint32_t *)malloc((size_t)(fn->nval ? fn->nval : 1u) * sizeof *val_nb_slot);
    elide_inst  = (uint8_t  *)calloc(fn->ninst ? fn->ninst : 1u, 1u);
    uint8_t  *non_direct = (uint8_t  *)calloc(fn->nval ? fn->nval : 1u, 1u);
    uint32_t *use_cnt    = (uint32_t *)calloc(fn->nval ? fn->nval : 1u, sizeof *use_cnt);
    if (!val_nb_slot || !elide_inst || !non_direct || !use_cnt) {
      free(val_nb_slot); free(elide_inst); free(non_direct); free(use_cnt);
      snprintf(why, 160, "oom");
      return GPU2_FALLBACK;
    }
    for (uint32_t v = 0; v < fn->nval; v++) val_nb_slot[v] = UINT32_MAX;
    for (uint32_t u = 0; u < bp->nuses; u++) {
      const BindUse *bu = &bp->uses[u];
      if (bu->slot == UINT32_MAX || bu->slot >= bp->nslots || bu->effect_id >= fn->ninst) continue;
      const V2Inst *in = &fn->insts[bu->effect_id];
      if ((in->flags & V2_F_DEAD) || in->dst >= fn->nval) continue;
      if (in->kind == V2_OP_LOAD_CB || in->kind == V2_OP_RESOLVE_VIEW ||
          in->kind == V2_OP_RESOLVE_SAMP || in->kind == V2_OP_LOAD_BD) {
        val_nb_slot[in->dst] = bu->slot;
      }
    }
    for (uint32_t i = 0; i < fn->ninst; i++) {
      const V2Inst *in = &fn->insts[i];
      if (in->flags & V2_F_DEAD) continue;
      for (uint32_t a = 0; a < in->nargs; a++) {
        V2Val v = fn->args[in->arg_off + a];
        if (v >= fn->nval || val_nb_slot[v] == UINT32_MAX) continue;
        const V2Inst *di = &fn->insts[fn->def_inst[v]];
        int direct = 0;
        if (di->kind == V2_OP_LOAD_CB) direct = (in->kind == V2_OP_CB_LOAD && a == 0u);
        else if (di->kind == V2_OP_RESOLVE_VIEW) direct = (in->kind == V2_OP_IMG_OP && a == 0u);
        else if (di->kind == V2_OP_RESOLVE_SAMP) direct = (in->kind == V2_OP_IMG_OP && (in->aux1 & 0x100u) && a == 1u);
        else if (di->kind == V2_OP_LOAD_BD) direct = ((in->kind == V2_OP_BD_LOAD || in->kind == V2_OP_BD_STORE) && a == 0u);
        if (!direct) non_direct[v] = 1u;
      }
    }
    for (uint32_t i = 0; i < fn->ninst; i++) {
      const V2Inst *in = &fn->insts[i];
      if ((in->flags & V2_F_DEAD) || in->dst >= fn->nval || val_nb_slot[in->dst] == UINT32_MAX) continue;
      if (in->kind == V2_OP_LOAD_BD) {
        if (non_direct[in->dst]) val_nb_slot[in->dst] = UINT32_MAX;
        else { elide_inst[i] = 1u; n_elided++; }
      } else if (in->kind == V2_OP_LOAD_CB || in->kind == V2_OP_RESOLVE_VIEW || in->kind == V2_OP_RESOLVE_SAMP) {
        if (!non_direct[in->dst]) { elide_inst[i] = 1u; n_elided++; }
      }
    }
    for (uint32_t i = 0; i < fn->ninst; i++) {
      const V2Inst *in = &fn->insts[i];
      if ((in->flags & V2_F_DEAD) || elide_inst[i]) continue;
      if (e2InstSkipsArgs(in, val_nb_slot, fn->nval)) continue;
      for (uint32_t a = 0; a < in->nargs; a++) {
        if (in->kind == V2_OP_RESULT_PART && a == 0u) continue;
        V2Val v = fn->args[in->arg_off + a];
        if (v < fn->nval) use_cnt[v]++;
      }
      if (in->kind == V2_OP_IMG_OP && (in->aux1 & 0x100u) && in->nargs >= 2u) {
        V2Val sv = fn->args[in->arg_off + 1u];
        if (sv < fn->nval && val_nb_slot[sv] == UINT32_MAX) {
          const V2Inst *si = &fn->insts[fn->def_inst[sv]];
          if (si->kind == V2_OP_RESOLVE_SAMP && si->nargs >= 3u) {
            V2Val w2v = fn->args[si->arg_off + 2u];
            if (w2v < fn->nval) use_cnt[w2v]++;
          }
        }
      }
    }
    for (uint32_t i = 0; i < fn->ninst; i++) {
      const V2Inst *in = &fn->insts[i];
      if ((in->flags & V2_F_DEAD) || elide_inst[i] || in->kind != V2_OP_RESULT_PART || in->nargs < 1u) continue;
      if (in->dst < fn->nval && use_cnt[in->dst] > 0u) {
        V2Val bv = fn->args[in->arg_off];
        if (bv < fn->nval) use_cnt[bv]++;
      }
    }
    for (uint32_t i = 0; i < fn->ninst; i++) {
      const V2Inst *in = &fn->insts[i];
      if ((in->flags & V2_F_DEAD) || elide_inst[i] || in->kind != V2_OP_SMEM_LOAD) continue;
      if (!(in->flags & (V2_F_COHERENT | V2_F_SIDE_FX)) && in->dst < fn->nval && use_cnt[in->dst] == 0u) {
        elide_inst[i] = 1u;
        n_elided++;
      }
    }
    for (uint32_t i = 0; i < fn->ninst; i++) {
      const V2Inst *in = &fn->insts[i];
      if ((in->flags & V2_F_DEAD) || elide_inst[i] || in->kind != V2_OP_RESULT_PART || in->nargs < 1u) continue;
      V2Val bv = fn->args[in->arg_off];
      if (bv < fn->nval && elide_inst[fn->def_inst[bv]]) {
        elide_inst[i] = 1u;
        n_elided++;
      }
    }
    free(non_direct);
    free(use_cnt);
  }

  // Determine which SSA values are used outside their defining block (or are PHI/PARAM)
  uint8_t *hoist = (uint8_t *)calloc(fn->nval ? fn->nval : 1u, 1u);
  if (!hoist) { free(val_nb_slot); free(elide_inst); snprintf(why, 160, "oom"); return GPU2_FALLBACK; }
  for (uint32_t i = 0; i < fn->ninst; i++) {
    const V2Inst *in = &fn->insts[i];
    if ((in->flags & V2_F_DEAD) || (elide_inst && elide_inst[i])) continue;
    if ((in->kind == V2_OP_PHI || in->kind == V2_OP_PARAM) && in->dst < fn->nval) hoist[in->dst] = 1u;
    // Indirect lookups during emission: V2_OP_IMG_OP reads V2_OP_RESOLVE_SAMP's args[2] (bias word),
    // and promoted V2_OP_BRANCH reads V2_OP_ANY's args[0] (mask value). Hoist them if cross-block!
    if (in->kind == V2_OP_RESOLVE_SAMP && in->nargs >= 3u &&
        (!val_nb_slot || in->dst >= fn->nval || val_nb_slot[in->dst] == UINT32_MAX)) {
      V2Val w2v = fn->args[in->arg_off + 2u];
      if (w2v < fn->nval && fn->insts[fn->def_inst[w2v]].kind != V2_OP_CONST) hoist[w2v] = 1u;
    }
    if (in->kind == V2_OP_ANY && in->nargs >= 1u) {
      V2Val mv = fn->args[in->arg_off];
      if (mv < fn->nval && fn->insts[fn->def_inst[mv]].kind != V2_OP_CONST) hoist[mv] = 1u;
    }
    if (e2InstSkipsArgs(in, val_nb_slot, fn->nval)) continue;
    for (uint32_t a = 0; a < in->nargs; a++) {
      V2Val v = fn->args[in->arg_off + a];
      if (v >= fn->nval) continue;
      uint32_t did = fn->def_inst[v];
      const V2Inst *di = &fn->insts[did];
      if (di->kind == V2_OP_CONST || (elide_inst && elide_inst[did])) continue;
      if (di->block != in->block || in->kind == V2_OP_PHI) hoist[v] = 1u;
    }
  }

  // Detect kills / stores / coherent SMEM / reflection metadata + transitive helper families
  int has_kills = 0, stores_mem = c->memWritten ? 1 : 0, stores_img = 0, has_coh_smem = 0;
  int uses_cb = 0, uses_gload = 0, uses_wb = 0, uses_bd = 0, uses_bd_load = 0, uses_bd_store = 0, uses_bload_fast = 0;
  int uses_nbd_load = 0, uses_nbd_store = 0;
  int uses_img_load = 0, uses_img_gather = 0;
  for (uint32_t i = 0; i < fn->ninst; i++) {
    const V2Inst *in = &fn->insts[i];
    if ((in->flags & V2_F_DEAD) || (elide_inst && elide_inst[i])) continue;
    if (in->kind == V2_OP_KILL) has_kills = 1;
    if (in->kind == V2_OP_BUF_STORE || in->kind == V2_OP_BD_STORE || in->kind == V2_OP_GLOBAL_STORE ||
        in->kind == V2_OP_BUF_ATOMIC || in->kind == V2_OP_GLOBAL_ATOMIC) stores_mem = 1;
    if (in->kind == V2_OP_SMEM_LOAD && (in->flags & V2_F_COHERENT)) has_coh_smem = 1;
    if (in->kind == V2_OP_LOAD_CB || in->kind == V2_OP_CB_LOAD) uses_cb = 1;
    if (in->kind == V2_OP_SMEM_LOAD || in->kind == V2_OP_GLOBAL_LOAD) uses_gload = 1;
    if (in->kind == V2_OP_LOAD_WB || in->kind == V2_OP_WB_LOAD) uses_wb = 1;
    if (in->kind == V2_OP_LOAD_BD) uses_bd = 1;
    if (in->kind == V2_OP_BD_LOAD) {
      uses_bd = 1; uses_bd_load = 1;
      if (val_nb_slot && in->nargs >= 1u && fn->args[in->arg_off] < fn->nval &&
          val_nb_slot[fn->args[in->arg_off]] != UINT32_MAX) uses_nbd_load = 1;
    }
    if (in->kind == V2_OP_BD_STORE) {
      uses_bd = 1; uses_bd_store = 1;
      if (val_nb_slot && in->nargs >= 1u && fn->args[in->arg_off] < fn->nval &&
          val_nb_slot[fn->args[in->arg_off]] != UINT32_MAX) uses_nbd_store = 1;
    }
    if (in->kind == V2_OP_BUF_LOAD) uses_bload_fast = 1;
    if (in->kind == V2_OP_IMG_OP) {
      if (in->flags & V2_F_SIDE_FX) stores_img = 1;
      const char *inm = c->op[in->aux0].i.row->name;
      if (!strncmp(inm, "image_load", 10)) uses_img_load = 1;
      else if (!strncmp(inm, "image_gather4", 13)) uses_img_gather = 1;
    }
  }

  // Emit header & shared runtime helpers:
  // Normal shaders (<32K words) get full always_inline; giant megashaders (>=32K words like 83K-word giant32x1)
  // keep heavy memory/format/rfl helpers out-of-line so Metal LLVM doesn't blow up to 30K+ basic blocks!
  int is_mega = (p->words >= 32768u);
  uint32_t n_buf_loads = 0u;
  for (uint32_t i = 0; i < fn->ninst; i++) {
    if (!(fn->insts[i].flags & V2_F_DEAD) && fn->insts[i].kind == V2_OP_BUF_LOAD) n_buf_loads++;
  }
  // RDNA2 Scalar K$ (non-coherent SMEM) is never invalidated by s_barrier; only s_dcache_inv/s_gl1_inv/glc/dlc
  // (all of which set c->coherent, has_coh_smem, or bail out of gpuc2) make SMEM coherent with vector stores.
  int const_smem = !c->coherent && !has_coh_smem;
  textAdd(out, "/* gpuc2 v1: psel_elim=%u/%u mulleg=%u/%u cb=%u wf=%u/%u views_dedup=%u */\n",
          fn->stat_psel_elim, fn->stat_psel_in, fn->stat_mulleg_elim, fn->stat_mulleg_in,
          fn->stat_cb_promoted, fn->stat_wf_elim, fn->stat_wf_found, fn->stat_views_dedup);
  if (bound_on) {
    textAdd(out, "/* gpuc2 bound: slots=%u specialize=%u elided=%u */\n",
            bp->nslots, vp->specialize, n_elided);
  }
  textAdd(out, "#include <metal_stdlib>\nusing namespace metal;\n");
  if (const_smem) textAdd(out, "#define XN_CONST_SMEM 1\n");
  textAdd(out, "#define SLOAD_PTR const device uint *\n#define SLOAD_UPTR %s\n",
          const_smem ? "const constant uint *" : "const device uint *");
  if (is_mega) {
    textAdd(out, "#define V2_MEGA 1\n"
                 "#define XN_AI\n"
                 "#define SLOAD_ATTR __attribute__((noinline)) static\n"
                 "#define BUF_ATTR __attribute__((noinline)) static\n"
                 "#define FMT_ATTR __attribute__((noinline)) static\n"
                 "#define V2_FMT_ATTR __attribute__((noinline)) static\n"
                 "#define V2_BLOAD_ATTR __attribute__((noinline)) static\n"
                 "#define V2_BDLD_ATTR inline\n"
                 "#define V2_BD_ATTR __attribute__((noinline, pure)) static\n"
                 "#define V2_CB_ATTR __attribute__((always_inline)) static inline\n"
                 "#define V2_CBLD_ATTR __attribute__((always_inline)) static inline\n"
                 "#define V2_GLD_ATTR inline\n"
                 "#define V2_IMG_ATTR inline\n"
                 "#define VIEW_ATTR __attribute__((noinline)) static\n");
  } else {
    textAdd(out, "#define XN_AI __attribute__((always_inline))\n"
                 "#define XN_LEAF_INLINE 1\n"
                 "#define XN_NOSLOW_SMEM 1\n"
                 "#define SLOAD_ATTR inline\n"
                 "#define BUF_ATTR inline\n"
                 "#define FMT_ATTR inline\n"
                 "#define V2_FMT_ATTR __attribute__((always_inline)) static inline\n"
                 "#define V2_BLOAD_ATTR %s\n"
                 "#define V2_BDLD_ATTR __attribute__((always_inline)) static inline\n"
                 "#define V2_BD_ATTR __attribute__((always_inline)) static inline\n"
                 "#define V2_CB_ATTR __attribute__((always_inline)) static inline\n"
                 "#define V2_CBLD_ATTR __attribute__((always_inline)) static inline\n"
                 "#define V2_GLD_ATTR __attribute__((always_inline)) static inline\n"
                 "#define V2_IMG_ATTR __attribute__((always_inline)) static inline\n"
                 "#define VIEW_ATTR inline\n",
                 n_buf_loads <= 256u ? "__attribute__((always_inline)) static inline" : "inline");
  }
  textAdd(out, "#define G_IS_FIRST simd_is_first()\n"
               "#define _gF(x) as_type<float>(x)\n"
               "#define _gU(x) as_type<uint>(float(x))\n");
  if (fn->rodata_full || fn->nrodata > 0u) {
    textAdd(out, "#define CODE %uu\nstatic constant uint code_[%u] = {", p->words, p->words);
    for (uint32_t k = 0; k < p->words; k++) textAdd(out, "%s0x%xu", k ? "," : "", p->code[k]);
    textAdd(out, "};\n");
  }
  { const char *lean = getenv("XNATIVE_LEAN");   // bit 1024 (dxil_emit.c has the others): the reads of v2_cb*_c stand inside their check
    if (p->stage == GPU_PIXEL && lean && (atoi(lean) & 1024)) textAdd(out, "#define V2_READ_IN_CHECK 1\n"); }
  textAdd(out, "%s%s", gpucPrelude, gpucApprox);
  if (fn->uses_memory || fn->uses_formats) {
    textAdd(out, "%s", gpucMemory);
    if (uses_cb || uses_gload || uses_wb || uses_bd || uses_bload_fast || fn->uses_formats)
      textAdd(out, "%s", v2XlateHelpers);
    if (uses_cb) textAdd(out, "%s", v2CbHelpers);
    if (uses_gload) textAdd(out, "%s", v2GloadHelpers);
    if (uses_wb) textAdd(out, "%s", v2WbHelpers);
    if (uses_bd_load || uses_bload_fast) textAdd(out, "%s", v2BloadSlowHelpers);
    if (uses_bd) textAdd(out, "%s", v2BdCoreHelpers);
    if (uses_bd_load) textAdd(out, "%s", v2BdLoadHelpers);
    if (uses_bload_fast) textAdd(out, "%s", v2BloadFastHelpers);
    if (stores_mem) textAdd(out, "%s", v2WriteHelpers);
    if (uses_bd_store) textAdd(out, "%s", v2BdStoreHelpers);
    if (fn->uses_bvh) textAdd(out, "#define BVH_ATTR %s\n%s", is_mega ? "__attribute__((noinline)) static" : "inline", v2BvhHelpers);
  }
  if (bound_on) {
    if (!(fn->uses_memory || fn->uses_formats) || !uses_cb)
      textAdd(out, "static constant uint v2_zero4_[4] = {0u, 0u, 0u, 0u};\n");
    if (uses_nbd_load) textAdd(out, "#define V2_HAS_NBD_LOAD 1\n");
    if (uses_nbd_store) textAdd(out, "#define V2_HAS_NBD_STORE 1\n");
    textAdd(out, "%s", gpucNative2);
  }
  if (fn->uses_formats && !fn->c->rtNative && rtPutDirect(fn->c)) { ((C *)fn->c)->putDirect = 1; rtQuickPut((C *)fn->c, out); textAdd(out, "%s", v2FmtHelpers); }
  else if (fn->uses_formats) textAdd(out, "%s%s", gpucFormats, v2FmtHelpers);
  if (fn->uses_views || fn->uses_samplers) {
    textAdd(out, "%s%s#define g_layer v2_layer\n#define g_vcls v2_vcls\n", gpucImages, v2ImgCoreHelpers);
    if (uses_img_load) textAdd(out, "%s", v2ImgReadHelpers);
    if (uses_img_gather) textAdd(out, "%s", v2ImgGatherHelpers);
    if (stores_img) textAdd(out, "%s", v2ImgStoreHelpers);
  }
  if (bound_on && vp && vp->specialize && vp->n_min_bufs) {   // facts for our own text; without them the text is as before
    textAdd(out, "%s", v2RowHelpers);
    if (fn->uses_formats) textAdd(out, "%s", v2PlainHelpers);
  }
  textAdd(out, "%s", v2LeafInlineDefs);

  // Stage prologue (exact match with pixel.c / compute.c ABI!)
  int compute_rounds = 0;
  if (p->stage == GPU_PIXEL) {
    static const char *const kHow[8] = {"sample_perspective", "center_perspective", "centroid_perspective", "", "sample_no_perspective", "center_no_perspective", "centroid_no_perspective", "flat"};
    if (fn->pixel_simd) {
      textAdd(out, "#define LANE lane\n#define BALLOT(m) uint(ulong(simd_ballot(m)))\n#define ANY(m) simd_any(m)\n#define LANES(v, l) simd_shuffle(v, ushort(l) & 31u)\n#define SHUFFLE(v, l) LANES(v, l)\n"
                   "__attribute__((always_inline)) static inline uint v2_rfl(uint v, bool m) { return SHUFFLE(v, ctz(BALLOT(m))); }\n"
                   "#define FENCE atomic_thread_fence(mem_flags::mem_device | mem_flags::mem_texture, memory_order_seq_cst, thread_scope_device);\n"
                   "#define FENCE_DEV atomic_thread_fence(mem_flags::mem_device, memory_order_seq_cst, thread_scope_device);\n"
                   "#define FENCE_TEX atomic_thread_fence(mem_flags::mem_texture, memory_order_seq_cst, thread_scope_device);\n"
                   "#define FENCE_TEX_TG atomic_thread_fence(mem_flags::mem_texture, memory_order_seq_cst, thread_scope_device);\n");
    } else {
      textAdd(out, "#define LANE lane\n#define BALLOT(m) uint(ushort(quad_ballot(m)))\n#define ANY(m) quad_any(m)\n#define LANES(v, l) quad_shuffle(v, ushort(l) & 3u)\n#define SHUFFLE(v, l) LANES(v, l)\n"
                   "__attribute__((always_inline)) static inline uint v2_rfl(uint v, bool m) { return SHUFFLE(v, ctz(BALLOT(m))); }\n"
                   "#define FENCE atomic_thread_fence(mem_flags::mem_device | mem_flags::mem_texture, memory_order_seq_cst, thread_scope_device);\n"
                   "#define FENCE_DEV atomic_thread_fence(mem_flags::mem_device, memory_order_seq_cst, thread_scope_device);\n"
                   "#define FENCE_TEX atomic_thread_fence(mem_flags::mem_texture, memory_order_seq_cst, thread_scope_device);\n"
                   "#define FENCE_TEX_TG atomic_thread_fence(mem_flags::mem_texture, memory_order_seq_cst, thread_scope_device);\n");
    }
    textAdd(out, "struct In {\nfloat4 pos_ [[position]];\n");
    uint8_t sem_w[32] = {0};
    for (unsigned a = 0; a < 32u; a++) for (int m = 0; m < 8; m++)
      if ((fn->attr_modes[a] >> m) & 1u) {
        unsigned s = p->attr[a].semantic;
        uint8_t w = !c->compactAttrs ? 3u : (fn->attr_chan[a] & 8u) ? 3u : (fn->attr_chan[a] & 4u) ? 2u : 1u;
        if (s < 32u && w > sem_w[s]) sem_w[s] = w;
      }
    for (unsigned s = 0; s < 32u; s++) if (sem_w[s]) r->attr_width_a |= (uint64_t)sem_w[s] << (2u * s);
    for (unsigned a = 0; a < 32u; a++) for (int h = 0; h < 3; h++) for (int m = 0; m < 8; m++)
      if ((fn->attr_modes[a] >> (8 * h + m)) & 1u) {
        unsigned s = p->attr[a].semantic;
        if (s < 32u) {
          if (h == 0) r->attr_read_a |= 1u << s;
          else if (h == 1) r->attr_read_l |= 1u << s;
          else r->attr_read_h |= 1u << s;
        }
      }
    uint32_t split_mask = 0u;
    if (c->compactAttrs) {
      unsigned base_n = (unsigned)__builtin_popcount(r->attr_read_a) +
                        (unsigned)__builtin_popcount(r->attr_read_l) +
                        (unsigned)__builtin_popcount(r->attr_read_h);
      unsigned room = base_n < 31u ? 31u - base_n : 0u;
      for (unsigned s = 0; s < 32u && room; s++) if (sem_w[s] == 2u) { split_mask |= 1u << s; room--; }
      for (unsigned a = 0; a < 32u; a++) for (int m = 0; m < 8; m++) if ((fn->attr_modes[a] >> m) & 1u) {
        unsigned s = p->attr[a].semantic, w = s < 32u ? sem_w[s] : 3u;
        if (w == 3u) textAdd(out, "float4 a%u [[user(a%u), %s]];\n", a, s, kHow[m]);
        else if (w == 2u && !(s < 32u && (split_mask >> s & 1u))) textAdd(out, "float3 a%u [[user(a%u), %s]];\n", a, s, kHow[m]);
      }
      for (unsigned a = 0; a < 32u; a++) for (int m = 0; m < 8; m++) if ((fn->attr_modes[a] >> m) & 1u) {
        unsigned s = p->attr[a].semantic, w = s < 32u ? sem_w[s] : 3u;
        if (w == 1u || (w == 2u && s < 32u && (split_mask >> s & 1u))) textAdd(out, "float2 a%u [[user(a%u), %s]];\n", a, s, kHow[m]);
      }
      for (unsigned a = 0; a < 32u; a++) for (int h = 1; h < 3; h++) for (int m = 0; m < 8; m++)
        if ((fn->attr_modes[a] >> (8 * h + m)) & 1u) {
          unsigned s = p->attr[a].semantic;
          textAdd(out, "half4 a%u%s [[user(%c%u), %s]];\n", a, h == 1 ? "l" : "h", h == 1 ? 'l' : 'h', s, kHow[m]);
        }
      for (unsigned a = 0; a < 32u; a++) for (int m = 0; m < 8; m++) if ((fn->attr_modes[a] >> m) & 1u) {
        unsigned s = p->attr[a].semantic;
        if (s < 32u && (split_mask >> s & 1u)) textAdd(out, "float a%uz [[user(z%u), %s]];\n", a, s, kHow[m]);
      }
    } else {
      for (unsigned a = 0; a < 32u; a++) for (int h = 0; h < 3; h++) for (int m = 0; m < 8; m++)
        if ((fn->attr_modes[a] >> (8 * h + m)) & 1u)
          textAdd(out, "float4 a%u%s [[user(%c%u), %s]];\n", a, h == 0 ? "" : h == 1 ? "l" : "h", h == 0 ? 'a' : h == 1 ? 'l' : 'h', p->attr[a].semantic, kHow[m]);
    }
    textAdd(out, "};\n");
    // Preserve exact RDNA2 v_interp_p2_f16 fp16 rounding on half4 [[stage_in]] attributes:
    // AGXMetalG17X promotes direct `fpext half (stage_in half4) to float` into iter.f32,
    // which shifts 12-bit G-buffer normals by +/-1 LSB vs hardware RDNA2/gpuc1.
    // An opaque-zero ushort4 XOR (env.window is an 8-byte-aligned pointer, never 1ul) keeps iter.f16!
    int has_half_in = c->compactAttrs && (r->attr_read_l || r->attr_read_h);
    int need_unpack = (split_mask != 0u) || has_half_in;
    if (need_unpack) {
      textAdd(out, "struct InUnpacked {\n");
      for (unsigned a = 0; a < 32u; a++) for (int h = 0; h < 3; h++) for (int m = 0; m < 8; m++)
        if ((fn->attr_modes[a] >> (8 * h + m)) & 1u) {
          unsigned s = p->attr[a].semantic;
          const char *ty = h != 0 ? "half4" : (s < 32u && sem_w[s] == 1u) ? "float2" : (s < 32u && sem_w[s] == 2u) ? "float3" : "float4";
          textAdd(out, "%s a%u%s;\n", ty, a, h == 0 ? "" : h == 1 ? "l" : "h");
        }
      textAdd(out, "};\n");
    }
    textAdd(out, "struct Out {\n");
    int dsb = c->dualSourceBlend && ((fn->exported_mask & 3u) == 3u);
    for (unsigned k = 0; k < 8u; k++) if ((fn->exported_mask >> k) & 1u) {
      const char *ty = e2IsUintTgt(c, k) ? "uint4" : e2IsSintTgt(c, k) ? "int4" : "float4";
      if (dsb && k <= 1u) textAdd(out, "%s o%u_ [[color(0), index(%u)]];\n", ty, k, k);
      else textAdd(out, "%s o%u_ [[color(%u)]];\n", ty, k, k);
    }
    if (fn->depth_out) textAdd(out, "float depth_ [[depth(any)]];\n");
    if (fn->stencil_out) textAdd(out, "uint stencil_ [[stencil]];\n");
    if (fn->coverage_out) textAdd(out, "uint coverage_ [[sample_mask]];\n");
    int any = fn->exported_mask || fn->depth_out || fn->stencil_out || fn->coverage_out;
    textAdd(out, "};\n#define END { %s", (p->flags & GPU_F_STIPPLE) ? "if (!covered_ || !valid_) discard_fragment(); " : has_kills ? "if (!valid_) discard_fragment(); " : "");
    if (any) {
      textAdd(out, "Out out_;");
      for (unsigned k = 0; k < 8u; k++) if ((fn->exported_mask >> k) & 1u) textAdd(out, " out_.o%u_ = o%u_;", k, k);
      if (fn->depth_out) textAdd(out, " out_.depth_ = depth_;");
      if (fn->stencil_out) textAdd(out, " out_.stencil_ = stencil_;");
      if (fn->coverage_out) textAdd(out, " out_.coverage_ = coverage_;");
      textAdd(out, " return out_; }\n");
    } else textAdd(out, "return; }\n");
    if (p->flags & GPU_F_EARLY_Z) textAdd(out, "[[early_fragment_tests]]\n");
    uint8_t planes[32] = {0};
    unsigned modes = 0;
    for (unsigned i = 0; i < fn->ninst; i++) {
      const V2Inst *in = &fn->insts[i];
      if (in->flags & V2_F_DEAD) continue;
      if (in->kind == V2_OP_PARAM) {
        for (unsigned k = 0; k < p->ninit; k++) {
          const gpuInit *g = &p->init[k];
          if (g->kind == GPU_IN_BARY && g->index < 7 && in->reg >= 256u + g->reg && in->reg < 256u + g->reg + g->count)
            modes |= 1u << g->index;
        }
      } else if (in->kind == V2_OP_INTERP && in->nargs && !(in->aux1 & 192u)) {
        planes[in->aux0] |= 1u << (in->aux1 & 3u);
        modes |= fn->attr_modes[in->aux0] & 127u;
      }
    }
    int use_front = 0, use_cov = 0;
    for (uint32_t k = 0; k < p->ninit; k++) if (p->init[k].vgpr) {
      for (unsigned j = 0; j < p->init[k].count; j++) if (fn->uses_v[p->init[k].reg + j]) {
        if (p->init[k].kind == GPU_IN_FRONT) use_front = 1;
        if (p->init[k].kind == GPU_IN_COVERAGE) use_cov = 1;
      }
    }
    textAdd(out, "[[fragment]] %s main0(In %s [[stage_in]], constant gpuEnv &env [[buffer(0)]]%s, uint lane [[%s]]%s%s",
            any ? "Out" : "void", need_unpack ? "in_raw_" : "in_",
            bound_on ? ", const device NativeSlot *ns_ [[buffer(1)]]" : "",
            fn->pixel_simd ? "thread_index_in_simdgroup" : "thread_index_in_quadgroup",
            use_front ? ", bool front_ [[front_facing]]" : "",
            use_cov ? ", uint mask_ [[sample_mask]]" : "");
    pixelBaryArgs(out, modes);
    textAdd(out, ") {\nconst float4 pos_ = %s.pos_;\n", need_unpack ? "in_raw_" : "in_");
    if (need_unpack) {
      textAdd(out, "InUnpacked in_;\n");
      if (has_half_in) textAdd(out, "const ushort4 _hm0 = ushort4(ushort(env.window == 1ul));\n");
      for (unsigned a = 0; a < 32u; a++) for (int h = 0; h < 3; h++) for (int m = 0; m < 8; m++)
        if ((fn->attr_modes[a] >> (8 * h + m)) & 1u) {
          unsigned s = p->attr[a].semantic;
          if (h == 0 && s < 32u && ((split_mask >> s) & 1u)) textAdd(out, "in_.a%u = float3(in_raw_.a%u, in_raw_.a%uz);\n", a, a, a);
          else if (h != 0 && has_half_in) textAdd(out, "in_.a%u%s = as_type<half4>(as_type<ushort4>(in_raw_.a%u%s) ^ _hm0);\n", a, h == 1 ? "l" : "h", a, h == 1 ? "l" : "h");
          else textAdd(out, "in_.a%u%s = in_raw_.a%u%s;\n", a, h == 0 ? "" : h == 1 ? "l" : "h", a, h == 0 ? "" : h == 1 ? "l" : "h");
        }
    }
    for (unsigned k = 0; k < 8u; k++) if ((fn->exported_mask >> k) & 1u)
      textAdd(out, "%s o%u_ = 0;\n", e2IsUintTgt(c, k) ? "uint4" : e2IsSintTgt(c, k) ? "int4" : "float4", k);
    if (fn->depth_out) textAdd(out, "float depth_ = 0.0f;\n");
    if (fn->stencil_out) textAdd(out, "uint stencil_ = 0u;\n");
    if (fn->coverage_out) textAdd(out, "uint coverage_ = ~0u;\n");
    if (p->flags & GPU_F_STIPPLE) { pixelStipple(out); has_kills = 1; }
    if (!(shaderGpucR61OffMask() & V2_R61_LATE_IP)) { lip_at = out->n; memcpy(lip_planes, planes, sizeof planes); }
    else pixelBaryPlanes(out, planes, fn->attr_modes);
    textAdd(out, "bool valid_ = true;\n");
    r->targets_written = fn->exported_mask; r->writes_depth = fn->depth_out;
    r->writes_stencil = fn->stencil_out; r->writes_coverage = fn->coverage_out; r->kills = has_kills;
  } else if (p->stage == GPU_VERTEX) {
    if (fn->uses_lds || ((p->flags & (GPU_F_RECT | GPU_F_CONSERVATIVE)) && (stores_mem || stores_img))) {
      free(hoist); free(val_nb_slot); free(elide_inst); snprintf(why, 160, "vs contract limit"); return GPU2_FALLBACK;
    }
    textAdd(out, "#define LANE 0u\n#define BALLOT(m) uint(m)\n#define BALLOT64(m) uint2(uint(m), 0u)\n#define ANY(m) (m)\n#define LANES(v, l) (v)\n#define SHUFFLE(v, l) (v)\n"
                 "#define v2_rfl(v, m) (v)\n"
                 "#define FENCE atomic_thread_fence(mem_flags::mem_device | mem_flags::mem_texture, memory_order_seq_cst, thread_scope_device);\n"
                 "#define FENCE_DEV atomic_thread_fence(mem_flags::mem_device, memory_order_seq_cst, thread_scope_device);\n"
                 "#define FENCE_TEX atomic_thread_fence(mem_flags::mem_texture, memory_order_seq_cst, thread_scope_device);\n"
                 "#define FENCE_TEX_TG atomic_thread_fence(mem_flags::mem_texture, memory_order_seq_cst, thread_scope_device);\n");
    uint32_t cc = p->clip_control;
    unsigned nclip = e2VsClipCount(cc);
    int has_rt = (cc & (1u << 18)) != 0u, has_vp = (cc & (1u << 19)) != 0u;
    textAdd(out, "struct Raw { float4 pos;");
    if (nclip) textAdd(out, " float clip[8];");
    if (has_rt) textAdd(out, " uint rt_index;");
    if (has_vp) textAdd(out, " uint vp_index;");
    for (unsigned k = 0; k < 32u; k++) if ((fn->exported_mask >> k) & 1u) textAdd(out, " uint4 p%u;", k);
    textAdd(out, " };\nstruct Out {\nfloat4 pos [[position, invariant]];\n");
    if (nclip + conservativeVertexClips(p, nclip)) textAdd(out, "float clip [[clip_distance]] [%u];\n", nclip + conservativeVertexClips(p, nclip));
    if (has_rt) textAdd(out, "uint rt_index [[render_target_array_index]];\n");
    if (has_vp) textAdd(out, "uint vp_index [[viewport_array_index]];\n");
    gridLayersMember(p, out);
    C tmp_c = *c; tmp_c.params = fn->exported_mask;
    outputMembers(&tmp_c, out);
    textAdd(out, "};\n#define END return o_;\nstatic Raw g_run(constant gpuEnv &env%s, uint vertex_, uint instance_, uint fetch_v_, uint fetch_i_) {\n(void)fetch_v_; (void)fetch_i_;\nRaw o_ = {};\n",
            bound_on ? ", const device NativeSlot *ns_" : "");
  } else if (p->stage == GPU_MESH) {
    static const char *const kTopo[3] = {"point", "line", "triangle"};
    unsigned lanes = p->group[0] * p->group[1] * p->group[2], waves = (lanes + 31u) / 32u, room = waves * 32u;
    unsigned nclip = e2MsClipCount(p->clip_control), attr_bytes = 0u;
    r->simd = 32; r->group[0] = room; r->group[1] = r->group[2] = 1; r->wave_split = 0;
    textAdd(out, "#define LANE lane\n#define BALLOT(m) uint(ulong(simd_ballot(m)))\n#define ANY(m) simd_any(m)\n#define LANES(v, l) simd_shuffle(v, ushort(l) & 31u)\n#define SHUFFLE(v, l) LANES(v, l)\n"
                 "__attribute__((always_inline)) static inline uint v2_rfl(uint v, bool m) { uint b = BALLOT(m); return SHUFFLE(v, b ? ctz(b) : 0u); }\n"
                 "#define FENCE atomic_thread_fence(mem_flags::mem_device | mem_flags::mem_texture, memory_order_seq_cst, thread_scope_device);\n"
                 "#define FENCE_DEV atomic_thread_fence(mem_flags::mem_device, memory_order_seq_cst, thread_scope_device);\n"
                 "#define FENCE_TEX atomic_thread_fence(mem_flags::mem_texture, memory_order_seq_cst, thread_scope_device);\n"
                 "#define FENCE_TEX_TG atomic_thread_fence(mem_flags::mem_texture, memory_order_seq_cst, thread_scope_device);\n");
    if (fn->uses_lds) e2EmitLdsHelpers(out, p, fn->lds_atomic);
    C tmp_c = *c; tmp_c.params = fn->exported_mask;
    uint32_t emitted_a = 0u, emitted_l = 0u, emitted_h = 0u, sm = compactSplitMask(&tmp_c);
    textAdd(out, "struct Raw { float4 pos;%s", nclip ? " float clip[8];" : "");
    for (unsigned k = 0; k < 32u; k++) if ((fn->exported_mask >> k) & 1u) {
      textAdd(out, " uint4 p%u;", k);
      int lo = p->attr[k].linear, hi = p->attr[k].sample;
      unsigned s = p->attr[k].semantic;
      if (c->compactAttrs && s >= 32u) { free(hoist); free(val_nb_slot); free(elide_inst); snprintf(why, 160, "mesh compact sem >= 32"); return GPU2_FALLBACK; }
      if (!lo && !hi) {
        unsigned w = !c->compactAttrs ? 3u : s < 32u ? (unsigned)((c->attrWidthA >> (2u * s)) & 3u) : 0u;
        if (w) { attr_bytes += w == 1u ? 8u : (w == 2u && ((sm >> s) & 1u)) ? 12u : 16u; if (s < 32u) emitted_a |= 1u << s; }
      }
      if (lo && (!c->compactAttrs || (s < 32u && ((c->extraAttrLMask >> s) & 1u)))) { attr_bytes += c->compactAttrs ? 8u : 16u; if (s < 32u) emitted_l |= 1u << s; }
      if (hi && (!c->compactAttrs || (s < 32u && ((c->extraAttrHMask >> s) & 1u)))) { attr_bytes += c->compactAttrs ? 8u : 16u; if (s < 32u) emitted_h |= 1u << s; }
    }
    uint32_t rem_a = c->extraAttrMask & ~emitted_a;
    for (unsigned s = 0; s < 32u; s++) if ((rem_a >> s) & 1u) {
      unsigned w = !c->compactAttrs ? 3u : (unsigned)((c->attrWidthA >> (2u * s)) & 3u);
      if (w) attr_bytes += w == 1u ? 8u : (w == 2u && ((sm >> s) & 1u)) ? 12u : 16u;
    }
    attr_bytes += (c->compactAttrs ? 8u : 16u) * ((unsigned)__builtin_popcount(c->extraAttrLMask & ~emitted_l) +
                                                  (unsigned)__builtin_popcount(c->extraAttrHMask & ~emitted_h));
    r->mesh_vertices = p->mesh_vertices; r->mesh_primitives = p->mesh_primitives;
    r->mesh_output_bytes = p->mesh_vertices * (16u + 4u * nclip + attr_bytes);
    unsigned raw_bytes = 16u + (nclip ? 32u : 0u) + 16u * (unsigned)__builtin_popcount(fn->exported_mask);
    int wide = meshWide(p, nclip, attr_bytes, raw_bytes, waves, fn->uses_lds ? p->lds_bytes : 0u, stores_mem || stores_img);
    if (wide == 2) r->mesh_vertices = 3u * WIDE_PRIMS, r->mesh_primitives = WIDE_PRIMS;
    if (wide) r->mesh_output_bytes = r->mesh_vertices * (16u + 4u * (nclip + conservativeClips(nclip)) + attr_bytes);
    if (r->mesh_output_bytes > 32768u) { free(hoist); free(val_nb_slot); free(elide_inst); snprintf(why, 160, "mesh output > 32768"); return GPU2_FALLBACK; }
    textAdd(out, " };\nstruct Vertex {\nfloat4 pos [[position, invariant]];\n");
    outputMembers(&tmp_c, out);
    if (nclip || wide) textAdd(out, "float clip [[clip_distance]] [%u];\n", nclip + (wide ? conservativeClips(nclip) : 0u));
    textAdd(out, "};\nstruct Primitive { bool culled [[primitive_culled]]; };\n");
    textAdd(out, "using Mesh = mesh<Vertex, Primitive, %u, %u, topology::%s>;\n", r->mesh_vertices, r->mesh_primitives, kTopo[p->mesh_topology]);
    if (wide) meshWideText(&tmp_c, out, wide, nclip, waves);
    if (!wide) {
      textAdd(out, "inline void g_out(Mesh mesh_, thread const Raw &r, bool vertex_, uint prim_, bool send_, uint count_, uint index_) {\n");
      textAdd(out, "if (vertex_ && index_ < %uu) {\nVertex o;\no.pos = r.pos;\n", p->mesh_vertices);
      for (unsigned k = 0, at = 0; k < 8u; k++) if ((p->clip_control >> k) & 1u) textAdd(out, "o.clip[%u] = r.clip[%u];\n", at++, k);
      outputParams(&tmp_c, out, "o", "r");
      textAdd(out, "mesh_.set_vertex(index_, o);\n}\n");
      textAdd(out, "if (index_ < %uu) {\nuint3 i = (uint3(prim_) >> uint3(0u, 10u, 20u)) & 511u;\nPrimitive q;\nq.culled = (prim_ >> 31) != 0u", p->mesh_primitives);
      for (unsigned k = 0; k <= p->mesh_topology; k++) textAdd(out, " || i.%c >= %uu", "xyz"[k], p->mesh_vertices);
      textAdd(out, ";\nif (q.culled) i = 0u;\n");
      for (unsigned k = 0; k <= p->mesh_topology; k++) textAdd(out, "mesh_.set_index(index_ * %uu + %uu, uchar(i.%c));\n", p->mesh_topology + 1u, k, "xyz"[k]);
      textAdd(out, "mesh_.set_primitive(index_, q);\n}\nif (send_) mesh_.set_primitive_count(min(count_, %uu));\n}\n", p->mesh_primitives);
    }
    if (!wide) textAdd(out, "inline uint g_number(uint3 at, uint3 n, constant gpuEnv &env) { if (env.dispatch[0]) n = uint3(env.dispatch[0], env.dispatch[1], env.dispatch[2]); at += uint3(env.group_base[0], env.group_base[1], env.group_base[2]); return at.x + n.x * (at.y + n.y * at.z); }\n");
    compute_rounds = fn->uses_barriers && waves > 1u && computeNeedsRounds(c);
    int bm = ((compute_rounds || fn->uses_lds) ? 1 : 0) | (stores_mem ? 2 : 0) | (stores_img ? 4 : 0);
    textAdd(out, "#define BARRIER_FLAGS (%s)\n#define BARRIER { threadgroup_barrier(BARRIER_FLAGS);%s }\n",
            barrierFlagsMask(bm), compute_rounds ? " threadgroup_barrier(mem_flags::mem_threadgroup);" : "");
    if (wide) textAdd(out, "#define END { WIDE_OUT(o_, vertex_, prim_, index_) WIDE_COUNT(sent_ && simd_ == 0u%s, count_)", fn->wave64 ? " && (sg_ & 1u) == 0u" : "");
    else textAdd(out, "#define END { g_out(mesh_, o_, vertex_, prim_, sent_ && simd_ == 0u%s, count_, index_);", fn->wave64 ? " && (sg_ & 1u) == 0u" : "");
    if (compute_rounds) textAdd(out, " if (simd_ == 0u) atomic_fetch_sub_explicit(&live_, 1u, memory_order_relaxed); for (;;) { threadgroup_barrier(mem_flags::mem_threadgroup); uint n_ = atomic_load_explicit(&live_, memory_order_relaxed); threadgroup_barrier(mem_flags::mem_threadgroup); if (n_ == 0u) break; }");
    meshWideEnd(out, wide, compute_rounds);
    textAdd(out, " return; }\n");
    textAdd(out, "[[mesh, max_total_threads_per_threadgroup(%u)]] void main0(Mesh mesh_, constant gpuEnv &env [[buffer(0)]]%s, uint3 group_ [[threadgroup_position_in_grid]], uint3 groups_ [[threadgroups_per_grid]], uint simd_ [[thread_index_in_simdgroup]], uint sg_ [[simdgroup_index_in_threadgroup]]) {\n",
            room, bound_on ? ", const device NativeSlot *ns_ [[buffer(1)]]" : "");
    if (compute_rounds) textAdd(out, "threadgroup atomic_uint live_;\n");
    if (fn->uses_lds) textAdd(out, "threadgroup %s lds_[%u];\n", fn->lds_atomic ? "atomic_uint" : "uint", p->lds_bytes > 3u ? (p->lds_bytes + 3u) / 4u : 1u);
    textAdd(out, "const uint index_ = sg_ * 32u + simd_, lane = index_ & %uu;\n", fn->wave64 ? 63u : 31u);
    if (compute_rounds) textAdd(out, "if (sg_ == 0u && simd_ == 0u) atomic_store_explicit(&live_, %uu, memory_order_relaxed);\nthreadgroup_barrier(mem_flags::mem_threadgroup);\n", waves);
    if (wide) meshWideStart(p, out, wide, waves);
    textAdd(out, "Raw o_ = {}; bool vertex_ = false, sent_ = false; uint prim_ = 0x80000000u, count_ = 0u;\n");
  } else {
    unsigned threads = p->group[0] * p->group[1] * p->group[2];
    int is_tg64 = (c->tg64 != 0);
    unsigned wsplit = (is_tg64 && c->waveSplit > 1u) ? c->waveSplit : 1u;
    unsigned waves = (is_tg64 && wsplit > 1u) ? 2u : (threads + 31u) / 32u;
    unsigned room = waves * 32u;
    r->simd = 32; r->group[0] = room; r->group[1] = r->group[2] = 1; r->wave_split = wsplit;
    compute_rounds = fn->uses_barriers && computeNeedsRounds(c);
    int borrow_lds = compute_rounds && fn->uses_lds && p->lds_bytes > 32764u;
    if (borrow_lds) fn->lds_atomic = 1;
    int bm = ((compute_rounds || fn->uses_lds || is_tg64) ? 1 : 0) | (stores_mem ? 2 : 0) | (stores_img ? 4 : 0);
    textAdd(out, "#define BARRIER_FLAGS (%s)\n", barrierFlagsMask(bm));
    if (borrow_lds) {
      textAdd(out,
        "#define BARRIER_M(F) { threadgroup_barrier(F); "
        "uint sv_ = 0u; if (sg_ == 0u && simd_ == 0u) { sv_ = atomic_load_explicit(&lds_[0], memory_order_relaxed); atomic_store_explicit(&lds_[0], 0u, memory_order_relaxed); } "
        "threadgroup_barrier(mem_flags::mem_threadgroup); "
        "if (simd_ == 0u) atomic_store_explicit(&lds_[0], 1u, memory_order_relaxed); "
        "threadgroup_barrier(mem_flags::mem_threadgroup); threadgroup_barrier(mem_flags::mem_threadgroup); "
        "if (sg_ == 0u && simd_ == 0u) atomic_store_explicit(&lds_[0], sv_, memory_order_relaxed); "
        "threadgroup_barrier(mem_flags::mem_threadgroup); }\n#define BARRIER BARRIER_M(BARRIER_FLAGS)\n"
        "#define END { for (;;) { threadgroup_barrier(mem_flags::mem_threadgroup); "
        "uint sv_ = 0u; if (sg_ == 0u && simd_ == 0u) { sv_ = atomic_load_explicit(&lds_[0], memory_order_relaxed); atomic_store_explicit(&lds_[0], 0u, memory_order_relaxed); } "
        "threadgroup_barrier(mem_flags::mem_threadgroup); threadgroup_barrier(mem_flags::mem_threadgroup); "
        "uint n_ = atomic_load_explicit(&lds_[0], memory_order_relaxed); threadgroup_barrier(mem_flags::mem_threadgroup); "
        "if (sg_ == 0u && simd_ == 0u) atomic_store_explicit(&lds_[0], sv_, memory_order_relaxed); "
        "threadgroup_barrier(mem_flags::mem_threadgroup); if (n_ == 0u) break; } return; }\n");
    } else if (compute_rounds) {
      textAdd(out, "#define BARRIER_M(F) { threadgroup_barrier(F); threadgroup_barrier(mem_flags::mem_threadgroup); }\n#define BARRIER BARRIER_M(BARRIER_FLAGS)\n"
                   "#define END { if (simd_ == 0u) atomic_fetch_sub_explicit(&live_, 1u, memory_order_relaxed); for (;;) { threadgroup_barrier(mem_flags::mem_threadgroup); uint n_ = atomic_load_explicit(&live_, memory_order_relaxed); threadgroup_barrier(mem_flags::mem_threadgroup); if (n_ == 0u) break; } return; }\n");
    } else {
      textAdd(out, "#define END return;\n");
    }
    if (is_tg64) {
      uint32_t xbank = (p->lds_bytes <= 32576u) ? 24u : 10u;
      textAdd(out, "#define LANE lane\n"
        "#define XCHG_BANK %uu\n"
        "#define BALLOT(m) uint(ulong(simd_ballot(m)))\n"
        "#define LANES(v, l) simd_shuffle(v, ushort(l) & 31u)\n"
        "#define BALLOT64(m) g_ballot64_tg(m, sg_, simd_, xchg_, xp_)\n"
        "#define ANY(m) g_any64_tg(m, sg_, simd_, xchg_, xp_)\n"
        "#define SHUFFLE(v, l) g_shuffle_tg(v, l, sg_, simd_, xchg_, xp_)\n"
        "#define SHUFFLE2(v, l) g_shuffle2_tg(v, l, sg_, simd_, xchg_, xp_)\n"
        "#define SHUFFLE3(v, l) g_shuffle3_tg(v, l, sg_, simd_, xchg_, xp_)\n"
        "#define SHUFFLE4(v, l) g_shuffle4_tg(v, l, sg_, simd_, xchg_, xp_)\n"
        "#define RFL1(v, m) g_rfl1_tg(v, m, sg_, simd_, xchg_, xp_)\n"
        "#define RFL2(v, m) g_rfl2_tg(v, m, sg_, simd_, xchg_, xp_)\n"
        "#define RFL3(v, m) g_rfl3_tg(v, m, sg_, simd_, xchg_, xp_)\n"
        "#define RFL4(v, m) g_rfl4_tg(v, m, sg_, simd_, xchg_, xp_)\n"
        "#define v2_rfl(v, m) RFL1(v, m)\n"
        "__attribute__((always_inline)) static inline uint2 g_ballot64_tg(bool m, uint sg_, uint simd_, threadgroup uint *x, thread uint &xp_) { uint b = uint(ulong(simd_ballot(m))); uint base = xp_ * XCHG_BANK; xp_ ^= 1u; if (simd_ == 0u) x[base + sg_] = b; threadgroup_barrier(mem_flags::mem_threadgroup); return uint2(x[base], x[base + 1u]); }\n"
        "__attribute__((always_inline)) static inline bool g_any64_tg(bool m, uint sg_, uint simd_, threadgroup uint *x, thread uint &xp_) { uint a = uint(simd_any(m)); uint base = xp_ * XCHG_BANK; xp_ ^= 1u; if (simd_ == 0u) x[base + sg_] = a; threadgroup_barrier(mem_flags::mem_threadgroup); return (x[base] | x[base + 1u]) != 0u; }\n"
        "__attribute__((always_inline)) static inline uint g_shuffle_tg(uint v, uint l, uint sg_, uint simd_, threadgroup uint *x, thread uint &xp_) { uint s = simd_shuffle(v, ushort(l & 31u)); uint base = xp_ * XCHG_BANK; xp_ ^= 1u; if (simd_ == 0u) x[base + sg_] = s; threadgroup_barrier(mem_flags::mem_threadgroup); return x[base + ((l >> 5) & 1u)]; }\n"
        "__attribute__((always_inline)) static inline uint2 g_shuffle2_tg(uint2 v, uint l, uint sg_, uint simd_, threadgroup uint *x, thread uint &xp_) { ushort li = ushort(l & 31u); uint s0 = simd_shuffle(v.x, li), s1 = simd_shuffle(v.y, li); uint base = xp_ * XCHG_BANK; xp_ ^= 1u; if (simd_ == 0u) { uint o = base + sg_ * 4u; x[o] = s0; x[o + 1u] = s1; } threadgroup_barrier(mem_flags::mem_threadgroup); uint r = base + ((l >> 5) & 1u) * 4u; return uint2(x[r], x[r + 1u]); }\n"
        "__attribute__((always_inline)) static inline uint3 g_shuffle3_tg(uint3 v, uint l, uint sg_, uint simd_, threadgroup uint *x, thread uint &xp_) { ushort li = ushort(l & 31u); uint s0 = simd_shuffle(v.x, li), s1 = simd_shuffle(v.y, li), s2 = simd_shuffle(v.z, li); uint base = xp_ * XCHG_BANK; xp_ ^= 1u; if (simd_ == 0u) { uint o = base + sg_ * 4u; x[o] = s0; x[o + 1u] = s1; x[o + 2u] = s2; } threadgroup_barrier(mem_flags::mem_threadgroup); uint r = base + ((l >> 5) & 1u) * 4u; return uint3(x[r], x[r + 1u], x[r + 2u]); }\n"
        "__attribute__((always_inline)) static inline uint4 g_shuffle4_tg(uint4 v, uint l, uint sg_, uint simd_, threadgroup uint *x, thread uint &xp_) { ushort li = ushort(l & 31u); uint s0 = simd_shuffle(v.x, li), s1 = simd_shuffle(v.y, li), s2 = simd_shuffle(v.z, li), s3 = simd_shuffle(v.w, li); uint base = xp_ * XCHG_BANK; xp_ ^= 1u; if (simd_ == 0u) { uint o = base + sg_ * 4u; x[o] = s0; x[o + 1u] = s1; x[o + 2u] = s2; x[o + 3u] = s3; } threadgroup_barrier(mem_flags::mem_threadgroup); uint r = base + ((l >> 5) & 1u) * 4u; return uint4(x[r], x[r + 1u], x[r + 2u], x[r + 3u]); }\n"
        "__attribute__((always_inline)) static inline uint g_rfl1_tg(uint v0, bool m, uint sg_, uint simd_, threadgroup uint *x, thread uint &xp_) { uint b = uint(ulong(simd_ballot(m))); ushort f = ushort(b ? ctz(b) : 0u); uint s0 = simd_shuffle(v0, f); uint base = xp_ * XCHG_BANK; xp_ ^= 1u; if (simd_ == 0u) { x[base + sg_ * 4u] = s0; x[base + 8u + sg_] = b; } threadgroup_barrier(mem_flags::mem_threadgroup); uint o = (x[base + 8u] == 0u && x[base + 9u] != 0u) ? 4u : 0u; return x[base + o]; }\n"
        "__attribute__((always_inline)) static inline uint2 g_rfl2_tg(uint2 v, bool m, uint sg_, uint simd_, threadgroup uint *x, thread uint &xp_) { uint b = uint(ulong(simd_ballot(m))); ushort f = ushort(b ? ctz(b) : 0u); uint s0 = simd_shuffle(v.x, f), s1 = simd_shuffle(v.y, f); uint base = xp_ * XCHG_BANK; xp_ ^= 1u; if (simd_ == 0u) { uint o = base + sg_ * 4u; x[o] = s0; x[o + 1u] = s1; x[base + 8u + sg_] = b; } threadgroup_barrier(mem_flags::mem_threadgroup); uint r = base + ((x[base + 8u] == 0u && x[base + 9u] != 0u) ? 4u : 0u); return uint2(x[r], x[r + 1u]); }\n"
        "__attribute__((always_inline)) static inline uint3 g_rfl3_tg(uint3 v, bool m, uint sg_, uint simd_, threadgroup uint *x, thread uint &xp_) { uint b = uint(ulong(simd_ballot(m))); ushort f = ushort(b ? ctz(b) : 0u); uint s0 = simd_shuffle(v.x, f), s1 = simd_shuffle(v.y, f), s2 = simd_shuffle(v.z, f); uint base = xp_ * XCHG_BANK; xp_ ^= 1u; if (simd_ == 0u) { uint o = base + sg_ * 4u; x[o] = s0; x[o + 1u] = s1; x[o + 2u] = s2; x[base + 8u + sg_] = b; } threadgroup_barrier(mem_flags::mem_threadgroup); uint r = base + ((x[base + 8u] == 0u && x[base + 9u] != 0u) ? 4u : 0u); return uint3(x[r], x[r + 1u], x[r + 2u]); }\n"
        "__attribute__((always_inline)) static inline uint4 g_rfl4_tg(uint4 v, bool m, uint sg_, uint simd_, threadgroup uint *x, thread uint &xp_) { uint b = uint(ulong(simd_ballot(m))); ushort f = ushort(b ? ctz(b) : 0u); uint s0 = simd_shuffle(v.x, f), s1 = simd_shuffle(v.y, f), s2 = simd_shuffle(v.z, f), s3 = simd_shuffle(v.w, f); uint base = xp_ * XCHG_BANK; xp_ ^= 1u; if (simd_ == 0u) { uint o = base + sg_ * 4u; x[o] = s0; x[o + 1u] = s1; x[o + 2u] = s2; x[o + 3u] = s3; x[base + 8u + sg_] = b; } threadgroup_barrier(mem_flags::mem_threadgroup); uint r = base + ((x[base + 8u] == 0u && x[base + 9u] != 0u) ? 4u : 0u); return uint4(x[r], x[r + 1u], x[r + 2u], x[r + 3u]); }\n", xbank);
    } else {
      textAdd(out, "#define LANE lane\n#define BALLOT(m) uint(ulong(simd_ballot(m)))\n#define ANY(m) simd_any(m)\n#define LANES(v, l) simd_shuffle(v, ushort(l) & 31u)\n#define SHUFFLE(v, l) LANES(v, l)\n"
                   "__attribute__((always_inline)) static inline uint v2_rfl(uint v, bool m) { uint b = BALLOT(m); return SHUFFLE(v, b ? ctz(b) : 0u); }\n");
    }
    textAdd(out, "#define FENCE atomic_thread_fence(mem_flags::mem_device | mem_flags::mem_texture, memory_order_seq_cst, thread_scope_device);\n"
                 "#define FENCE_DEV atomic_thread_fence(mem_flags::mem_device, memory_order_seq_cst, thread_scope_device);\n"
                 "#define FENCE_TEX atomic_thread_fence(mem_flags::mem_texture, memory_order_seq_cst, thread_scope_device);\n"
                 "#define FENCE_TEX_TG atomic_thread_fence(mem_flags::mem_texture, memory_order_relaxed, thread_scope_threadgroup);\n");
    if (fn->uses_lds) e2EmitLdsHelpers(out, p, fn->lds_atomic);
    if (is_tg64 && wsplit > 1u) textAdd(out, "/* XN_WAVE_SPLIT=%u */\n", wsplit);
    textAdd(out, "[[kernel, max_total_threads_per_threadgroup(%u)]] void main0(constant gpuEnv &env [[buffer(0)]]%s, uint3 group_ [[threadgroup_position_in_grid]], uint simd_ [[thread_index_in_simdgroup]], uint sg_ [[simdgroup_index_in_threadgroup]]) {\n",
            room, bound_on ? ", const device NativeSlot *ns_ [[buffer(1)]]" : "");
    if (compute_rounds && !borrow_lds) textAdd(out, "threadgroup atomic_uint live_;\n");
    if (fn->uses_lds) textAdd(out, "threadgroup %s lds_[%u];\n", fn->lds_atomic ? "atomic_uint" : "uint", p->lds_bytes > 3u ? (p->lds_bytes + 3u) / 4u : 1u);
    if (is_tg64) {
      int need_xchg = 0;
      for (uint32_t i = 0; i < fn->ninst && !need_xchg; i++) {
        const V2Inst *in = &fn->insts[i];
        if (in->flags & V2_F_DEAD) continue;
        if (in->kind == V2_OP_BALLOT || in->kind == V2_OP_READFIRSTLANE || in->kind == V2_OP_READLANE ||
            (in->kind == V2_OP_ANY && in->aux0 == 0u) ||
            (in->kind == V2_OP_PIXEL_REDUCE && (in->aux0 & 0x100u))) need_xchg = 1;
      }
      if (need_xchg) textAdd(out, "threadgroup uint xchg_[%u]; uint xp_ = 0u;\n", (p->lds_bytes <= 32576u) ? 48u : 20u);
    }
    if (is_tg64 && wsplit > 1u) {
      textAdd(out, "const uint sub_w_ = group_.z %% %uu, gz_ = group_.z / %uu;\n", wsplit, wsplit);
      textAdd(out, "const uint index_ = sub_w_ * 64u + sg_ * 32u + simd_, lane = sg_ * 32u + simd_;\n");
    } else {
      textAdd(out, "const uint index_ = sg_ * 32u + simd_, lane = index_ & %uu;\n", fn->wave64 ? 63u : 31u);
    }
    if (compute_rounds && !borrow_lds) textAdd(out, "if (sg_ == 0u && simd_ == 0u) atomic_store_explicit(&live_, %uu, memory_order_relaxed);\nthreadgroup_barrier(mem_flags::mem_threadgroup);\n", waves);
  }

  r->stores_memory = stores_mem;
  r->reads_views = fn->uses_views;
  r->stores_image = stores_img;
  r->reads_samplers = fn->uses_samplers;
  r->atomic64 = 0u;
  for (uint32_t i = 0; i < fn->ninst; i++) {
    const V2Inst *in = &fn->insts[i];
    if (!(in->flags & V2_F_DEAD) && in->kind == V2_OP_IMG_OP && in->aux0 < fn->c->nop &&
        V2_IMG_IS_ATOM64(fn->c->op[in->aux0].i.row->name, in->aux1)) { r->atomic64 = 1u; break; }
  }
  for (uint32_t b = 0; b < fn->nblock; b++) if (fn->blocks[b].reachable && fn->blocks[b].header) r->loops = 1;

  // Verify every live non-IMG V2_OP_RESULT_PART immediately follows its producer in the same block
  // with no intervening multi-word load -> allows reusing 16 scalar _tmr1.._tmr15 temps (0 _mr* allocas!)
  int share_mr = 1;
  for (uint32_t ri = 0; ri < fn->nrpo && share_mr; ri++) {
    const V2Block *bk = &fn->blocks[fn->rpo[ri]];
    V2Val last_mw = V2_VAL_NONE;
    for (uint32_t k = 0; k < bk->ninst && share_mr; k++) {
      uint32_t iid = bk->insts[k];
      const V2Inst *in = &fn->insts[iid];
      if ((in->flags & V2_F_DEAD) || (elide_inst && elide_inst[iid])) continue;
      if (in->kind == V2_OP_RESULT_PART) {
        V2Val bv = fn->args[in->arg_off];
        if (bv < fn->nval && fn->insts[fn->def_inst[bv]].kind != V2_OP_IMG_OP &&
            fn->insts[fn->def_inst[bv]].kind != V2_OP_VFETCH) {
          if (bv != last_mw || in->aux0 == 0u || in->aux0 >= 16u) share_mr = 0;
        }
      } else if (in->kind == V2_OP_SMEM_LOAD || in->kind == V2_OP_WB_LOAD || in->kind == V2_OP_CB_LOAD ||
                 in->kind == V2_OP_BD_LOAD || in->kind == V2_OP_BUF_LOAD || in->kind == V2_OP_GLOBAL_LOAD || in->kind == V2_OP_BVH_INTERSECT ||
                 (in->kind == V2_OP_LDS_OP && in->aux1 != 1u && in->aux1 != 2u)) {
        last_mw = in->dst;
      }
    }
  }

  // Out-of-SSA linear-scan slot coloring for hoisted cross-block & PHI locals
  uint32_t nslots[7] = {0};
  uint32_t *val_slot = e2ColorSlots(fn, hoist, elide_inst, val_nb_slot, nslots);
  // Shared cycle-breaker & multi-word load temps (replaces 65,000+ per-inst Clang allocas!)
  if (bound_on) textAdd(out, "(void)ns_;\n");
  if (fn->uses_bvh) textAdd(out, "constant ulong *bvh_win_ = (constant ulong *)env.window;\n");
  textAdd(out, "uint _tpu=0u; bool _tpb=false; ulong _tpq=0ul;\n");
  if (nslots[3] > 0u || (!bound_on && fn->stat_cb_promoted > 0u)) textAdd(out, "V2CB_c _tpcc;\n");
  if (nslots[4] > 0u || (!bound_on && fn->stat_cb_promoted > 0u)) textAdd(out, "V2CB_d _tpcd;\n");
  if (nslots[5] > 0u) textAdd(out, "WinBase _tpwb;\n");
  if (nslots[6] > 0u) textAdd(out, "V2BD _tpbd;\n");
  if (share_mr) {
    textAdd(out, "uint _tco=0u,_tmr1=0u,_tmr2=0u,_tmr3=0u,_tmr4=0u,_tmr5=0u,_tmr6=0u,_tmr7=0u,_tmr8=0u,_tmr9=0u,_tmr10=0u,_tmr11=0u,_tmr12=0u,_tmr13=0u,_tmr14=0u,_tmr15=0u;\n"
                 "ulong _tsa=0ul; uint2 _ts2=0u; uint4 _ts4=0u,_tbd=0u,_tbr=0u; const constant uint *_tsp=nullptr; const device uint *_tspd=nullptr;\n");
  }
  if (val_slot) {
    static const char *const kTy[7]  = { "uint", "bool", "ulong", "V2CB_c", "V2CB_d", "WinBase", "V2BD" };
    static const char *const kPfx[7] = { "u", "b", "q", "cc", "cd", "wb", "bd" };
    static const char *const kIni[7] = { "=0u", "=false", "=0ul", "", "", "", "" };
    for (int cls = 0; cls < 7; cls++) {
      for (uint32_t s = 0; s < nslots[cls]; s++) {
        if ((s & 15u) == 0u) textAdd(out, "%s ", kTy[cls]);
        else textAdd(out, ",");
        textAdd(out, "%s%u_%s", kPfx[cls], s, kIni[cls]);
        if ((s & 15u) == 15u || s + 1u == nslots[cls]) textAdd(out, ";\n");
      }
    }
  } else {
    for (uint32_t i = 0; i < fn->ninst; i++) {
      const V2Inst *in = &fn->insts[i];
      if ((in->flags & V2_F_DEAD) || (elide_inst && elide_inst[i]) || in->dst == V2_VAL_NONE || !hoist[in->dst]) continue;
      if (in->kind == V2_OP_CONST) continue;
      if (in->type == V2_T_BOOL) textAdd(out, "bool v%u_ = false;\n", in->dst);
      else if (in->type == V2_T_U64) textAdd(out, "ulong v%u_ = 0ul;\n", in->dst);
      else if (in->type == V2_T_CB || in->type == V2_T_WINBASE || in->type == V2_T_RAWBUF) textAdd(out, "%s v%u_;\n", e2TypeStr(in), in->dst);
      else textAdd(out, "uint v%u_ = 0u;\n", in->dst);
    }
  }

  Emit2 e = { .fn = fn, .c = c, .out = out, .hoist_val = hoist, .val_slot = val_slot, .lane_pred = BDD_TRUE, .compute_rounds = compute_rounds, .share_mr = share_mr, .tg64_bank = (p->lds_bytes <= 32576u) ? 24u : 10u, .bp = bound_on ? bp : NULL, .vp = bound_on ? vp : NULL, .val_nb_slot = val_nb_slot, .elide_inst = elide_inst };

  e2PlanViewOnce(&e);

  // Emit PARAM initializations at entry
  for (uint32_t k = 0; k < fn->blocks[0].ninst; k++) {
    const V2Inst *in = &fn->insts[fn->blocks[0].insts[k]];
    if (!(in->flags & V2_F_DEAD) && in->kind == V2_OP_PARAM) e2EmitParamInit(&e, in);
  }

  int unwritten = 0;
  e.unwritten = &unwritten;
  // Try structured control flow first; fall back cleanly to compact switch on irreducible CFGs
  v2ComputePostDom(fn);
  uint8_t *vis = (uint8_t *)calloc(fn->nblock ? fn->nblock : 1u, 1u);
  uint8_t *is_dag_blk = (uint8_t *)calloc(fn->nblock ? fn->nblock : 1u, 1u);
  int is_struct = vis && is_dag_blk && fn->reducible && e2CheckStruct(fn, 0u, -1, -1, -1, vis, is_dag_blk, 0);
  if (is_struct) {
    for (uint32_t ri = 0; ri < fn->nrpo; ri++) if (!vis[fn->rpo[ri]]) { is_struct = 0; break; }
  }
  free(vis);
  e.is_dag_blk = is_dag_blk;

  uint8_t *promote_blk = NULL, *skip_any = NULL;
  if (is_struct || fn->reducible) {
    promote_blk = (uint8_t *)calloc(fn->nblock ? fn->nblock : 1u, 1u);
    skip_any = (uint8_t *)calloc(fn->ninst ? fn->ninst : 1u, 1u);
    if (promote_blk && skip_any) {
      v2PlanPromotions(fn, promote_blk, skip_any);
      if (fn->c->p->stage == GPU_COMPUTE && (fn->c->p->forms & SHADER_FORM_OWN) && fn->reducible) e2PlanOwn(fn, promote_blk, skip_any);
      e2PlanTg64LocalAny(fn, skip_any, is_struct, is_dag_blk);
      e.promote_blk = promote_blk;
      e.skip_any = skip_any;
    }
  }
  // All three emitters produce goto-free C: a statement at the function's top level is
  // reached by every lane that has not left through END/return (Ramsey forward jumps are
  // do{..break..}while(0) regions, so skipped code sits at depth >= 1).
  e.lip_hz = (lip_at != SIZE_MAX);
  if (is_struct) {
    e2EmitStructured(&e, 0u, -1, -1, -1);
  } else if (fn->reducible) {
    e2EmitRamsey(&e);
  } else {
    e2EmitSwitch(&e);
  }
  if (lip_at != SIZE_MAX) {
    // A refused parse keeps every plane at entry (the markers are dropped with the tail copy).
    unsigned nip = 0;
    int mv = gpuc2LateIpSplice(out, lip_at, lip_planes, fn->attr_modes, &nip);
    if (mv < 0) {
      Text tail = {0};
      textAdd(&tail, "%s", out->p + lip_at);
      out->n = lip_at; out->p[lip_at] = 0;
      pixelBaryPlanes(out, lip_planes, fn->attr_modes);
      for (const char *q = tail.p; q && *q;) {
        const char *m = strstr(q, "/*R61HZ*/");
        size_t len = m ? (size_t)(m - q) : strlen(q);
        if (len) textAdd(out, "%.*s", (int)len, q);
        q = m ? m + 9 : q + len;
      }
      free(tail.p);
    }
    const char *dg = getenv("XNATIVE_GPUC_OPT_DIAG");
    if (dg && dg[0] == '1') fprintf(stderr, "[LIP61] planes=%u moved=%d struct=%d\n", nip, mv, is_struct);
  }

  textAdd(out, "}\n");
  if (p->stage == GPU_VERTEX) {
    C tmp_c = *c; tmp_c.params = fn->exported_mask;
    const char *nb_arg = bound_on ? ", ns_" : "";
    textAdd(out, "[[vertex]] Out main0(constant gpuEnv &env [[buffer(0)]]%s, uint v_ [[vertex_id]], uint bv_ [[base_vertex]], uint i_ [[instance_id]], uint bi_ [[base_instance]]) {\nuint v = v_ - bv_, i = i_ - bi_;\nRaw r;\n",
            bound_on ? ", const device NativeSlot *ns_ [[buffer(1)]]" : "");
    if (p->flags & GPU_F_RECT) {
      textAdd(out, "uint at = v %% 6u, base = v / 6u * 3u, add_ = env.scratch == 0ul ? bv_ : any(uint2(env.dispatch[0], env.dispatch[1]) != 0u) ? ((device const uint *)as_type<ulong>(uint2(env.dispatch[0], env.dispatch[1])))[3] : env.group_base[1];\n");
      textAdd(out, "#define CORNER(k) (env.scratch == 0ul ? (k) : env.group_base[0] == 2u ? ((device const uint *)env.scratch)[bv_ + (k)] : uint(((device const ushort *)env.scratch)[bv_ + (k)]))\n");
      textAdd(out, "if (at < 3u) {\n  uint n_ = CORNER(base + at); r = g_run(env%s, n_, i, add_ + n_, i_);\n} else {\n", nb_arg);
      textAdd(out, "  uint n0_ = CORNER(base), n1_ = CORNER(base + 1u), n2_ = CORNER(base + 2u);\n  Raw r0 = g_run(env%s, n0_, i, add_ + n0_, i_), r1 = g_run(env%s, n1_, i, add_ + n1_, i_), r2 = g_run(env%s, n2_, i, add_ + n2_, i_);\n", nb_arg, nb_arg, nb_arg);
      textAdd(out, "  bool c0 = (r0.pos.x == r1.pos.x && r0.pos.y == r2.pos.y) || (r0.pos.x == r2.pos.x && r0.pos.y == r1.pos.y);\n");
      textAdd(out, "  bool c1 = !c0 && ((r1.pos.x == r0.pos.x && r1.pos.y == r2.pos.y) || (r1.pos.x == r2.pos.x && r1.pos.y == r0.pos.y));\n");
      textAdd(out, "  bool c2 = !c0 && !c1 && ((r2.pos.x == r0.pos.x && r2.pos.y == r1.pos.y) || (r2.pos.x == r1.pos.x && r2.pos.y == r0.pos.y));\n");
      textAdd(out, "  if (!c0 && !c1 && !c2) c0 = true;\n");
      textAdd(out, "  if (c0) {\n    if (at == 3u) r = r2; else if (at == 4u) r = r1; else {\n      r = r2; r.pos = r1.pos + r2.pos - r0.pos;\n");
      for (unsigned k = 0; k < 32u; k++) if ((fn->exported_mask >> k) & 1u) {
        if (p->attr[k].linear || p->attr[k].sample)
          textAdd(out, "      r.p%u = uint4(as_type<uint>(as_type<half2>(r1.p%u.x) + as_type<half2>(r2.p%u.x) - as_type<half2>(r0.p%u.x)), as_type<uint>(as_type<half2>(r1.p%u.y) + as_type<half2>(r2.p%u.y) - as_type<half2>(r0.p%u.y)), as_type<uint>(as_type<half2>(r1.p%u.z) + as_type<half2>(r2.p%u.z) - as_type<half2>(r0.p%u.z)), as_type<uint>(as_type<half2>(r1.p%u.w) + as_type<half2>(r2.p%u.w) - as_type<half2>(r0.p%u.w)));\n", k, k, k, k, k, k, k, k, k, k, k, k, k);
        else
          textAdd(out, "      r.p%u = as_type<uint4>(as_type<float4>(r1.p%u) + as_type<float4>(r2.p%u) - as_type<float4>(r0.p%u));\n", k, k, k, k);
      }
      textAdd(out, "    }\n  } else if (c1) {\n    if (at == 3u) r = r0; else if (at == 4u) r = r2; else {\n      r = r2; r.pos = r0.pos + r2.pos - r1.pos;\n");
      for (unsigned k = 0; k < 32u; k++) if ((fn->exported_mask >> k) & 1u) {
        if (p->attr[k].linear || p->attr[k].sample)
          textAdd(out, "      r.p%u = uint4(as_type<uint>(as_type<half2>(r0.p%u.x) + as_type<half2>(r2.p%u.x) - as_type<half2>(r1.p%u.x)), as_type<uint>(as_type<half2>(r0.p%u.y) + as_type<half2>(r2.p%u.y) - as_type<half2>(r1.p%u.y)), as_type<uint>(as_type<half2>(r0.p%u.z) + as_type<half2>(r2.p%u.z) - as_type<half2>(r1.p%u.z)), as_type<uint>(as_type<half2>(r0.p%u.w) + as_type<half2>(r2.p%u.w) - as_type<half2>(r1.p%u.w)));\n", k, k, k, k, k, k, k, k, k, k, k, k, k);
        else
          textAdd(out, "      r.p%u = as_type<uint4>(as_type<float4>(r0.p%u) + as_type<float4>(r2.p%u) - as_type<float4>(r1.p%u));\n", k, k, k, k);
      }
      textAdd(out, "    }\n  } else {\n    if (at == 3u) r = r0; else if (at == 5u) r = r1; else {\n      r = r1; r.pos = r0.pos + r1.pos - r2.pos;\n");
      for (unsigned k = 0; k < 32u; k++) if ((fn->exported_mask >> k) & 1u) {
        if (p->attr[k].linear || p->attr[k].sample)
          textAdd(out, "      r.p%u = uint4(as_type<uint>(as_type<half2>(r0.p%u.x) + as_type<half2>(r1.p%u.x) - as_type<half2>(r2.p%u.x)), as_type<uint>(as_type<half2>(r0.p%u.y) + as_type<half2>(r1.p%u.y) - as_type<half2>(r2.p%u.y)), as_type<uint>(as_type<half2>(r0.p%u.z) + as_type<half2>(r1.p%u.z) - as_type<half2>(r2.p%u.z)), as_type<uint>(as_type<half2>(r0.p%u.w) + as_type<half2>(r1.p%u.w) - as_type<half2>(r2.p%u.w)));\n", k, k, k, k, k, k, k, k, k, k, k, k, k);
        else
          textAdd(out, "      r.p%u = as_type<uint4>(as_type<float4>(r0.p%u) + as_type<float4>(r1.p%u) - as_type<float4>(r2.p%u));\n", k, k, k, k);
      }
      textAdd(out, "    }\n  }\n}\n");
    } else if (p->flags & GPU_F_CONSERVATIVE) {
      conservativeVertex(&tmp_c, out, nb_arg, e2VsClipCount(p->clip_control) != 0u);
    } else {
      textAdd(out, "r = g_run(env%s, v, i, v_, i_);\n", nb_arg);
    }
    textAdd(out, "Out o;\no.pos = r.pos;\n"); conservativeOnceText(p, out); gridLayersText(p, out);
    uint32_t cc = p->clip_control;
    if (e2VsClipCount(cc)) {
      for (unsigned k = 0, at = 0; k < 8u; k++)
        if (((cc >> k) & 1u) && (cc & (k < 4u ? (1u << 22) : (1u << 23)))) textAdd(out, "o.clip[%u] = r.clip[%u];\n", at++, k);
    }
    if (conservativeVertexClips(p, e2VsClipCount(cc))) conservativeClipText(out, e2VsClipCount(cc));
    if (cc & (1u << 18)) textAdd(out, "o.rt_index = r.rt_index;\n");
    if (cc & (1u << 19)) textAdd(out, "o.vp_index = r.vp_index;\n");
    outputParams(&tmp_c, out, "o", "r");
    textAdd(out, "return o;\n}\n");
  }
  free(is_dag_blk);
  free(promote_blk);
  free(skip_any);
  free(val_slot);
  free(hoist);
  free(val_nb_slot);
  free(elide_inst);

  for (uint32_t v = 0; e.view_once && v < fn->nval; v++) if ((e.view_once[v] & 6u) == 4u && !e.err) e2Fail(&e, "a picture's handle is read but never fetched");
  if (unwritten && !e.err) e2Fail(&e, "%d reads of a question that is not written", unwritten);
  if (e.err) {
    snprintf(why, 160, "gpuc2 emit: %s", e.why);
    free(e.view_once); return GPU2_FALLBACK;
  }
  free(e.view_once); return GPU2_OK;
}

int gpuc2EmitMetal(V2Func *fn, Text *out, gpuReflect *r, char why[160]) {
  return gpuc2EmitBound(fn, NULL, NULL, out, r, why);
}
