// MC2-RT-GPU (xn/mcore2/10_RT_GPU.md, include/xn_rt.h): the Metal helpers of the read-through variant. Emitted only when
// gpuOptions.readthrough is set and the shader has a raw read site (C.usesRx), so flag-off MSL is byte-identical.
//
// Each raw read site keeps its load and then makes ONE call to a non-inlined helper, x = g_rx_*(<access>, x, env):
//   - the helper returns x at once when the read-through buffer (env word 14) is 0;
//   - else it checks the 4 KiB page bitmap (first/last page of the span; the summary word is voted per SIMD group:
//     the first active lane loads it and broadcasts it, lanes whose word differs load their own);
//   - on a hit it calls the slow path, which finds the entry, gathers the twin bytes (xn_rt_gather, the decode shared
//     with the C tests), compares them with the memory bytes, counts, samples mismatches, and in LIVE mode (header
//     word 1) replaces the bytes; in SHADOW mode (test mode) it returns the memory bytes.
// No per-site inline work beyond the call (an inlined check at every site made Apple's backend 14x slower, 07 §4).
#include "gpuc.h"
#include <stdlib.h>
#include <string.h>
#include "xn_rt.h"
#define XN_RT_DEV XN_RT_DEV  // kept as tokens in the MSL text; defined there
#define XN_RT_THR XN_RT_THR
#define XN_RT_TEXEL XN_RT_TEXEL
#define RX_STR_(...) #__VA_ARGS__
#define RX_STR(...) RX_STR_(__VA_ARGS__)
static const char rxTypes[] = RX_STR(XN_RT_TYPES);
static const char rxFuncs[] = RX_STR(XN_RT_FUNCS);
static const char rxTree[] = RX_STR(XN_RT_TREE_FUNCS);
static const char rxHead[] =
  "#define XN_RT_DEV device const\n"
  "#define XN_RT_THR thread\n"
  "#define XN_RT_TEXEL(t, c, b) g_rx_texel(t, c, b)\n";
static const char rxMid[] =
  "static_assert(sizeof(XnRtTwin) == 704, \"XnRtTwin layout\");\n"
  // The element's little-endian bits: a uint view of the twin (family 0: the Metal format holds the guest bits), or a
  // depth read (D16: rint(v * 65535); D32F: the float's bits).
  "inline void g_rx_texel(device const XnRtTwin *t, thread uint *c, thread uint *b) {\n"
  "  uint4 v = uint4(0u); float f = 0.0f;\n"
  "  switch (t->kind) {\n"
  "  case 0u: v = (*(device const texture2d<uint> *)&t->tex).read(uint2(c[0], c[1]), c[3]); break;\n"
  "  case 1u: v = (*(device const texture2d_array<uint> *)&t->tex).read(uint2(c[0], c[1]), c[2], c[3]); break;\n"
  "  case 2u: v = (*(device const texture3d<uint> *)&t->tex).read(uint3(c[0], c[1], c[2]), c[3]); break;\n"
  "  case 3u: f = (*(device const depth2d<float> *)&t->tex).read(uint2(c[0], c[1]), c[3]); break;\n"
  "  default: f = (*(device const depth2d_array<float> *)&t->tex).read(uint2(c[0], c[1]), c[2], c[3]); break;\n"
  "  }\n"
  "  if (t->kind >= 3u) v.x = t->fmt == 1u ? uint(rint(f * 65535.0f)) : as_type<uint>(f);\n"
  "  b[0] = v.x; b[1] = v.y; b[2] = v.z; b[3] = v.w;\n"
  "}\n";
static const char rxCore[] =
  // The env word: the buffer address (4 KiB aligned) | the table root this draw / dispatch latched at encode (MC2-RTTAB).
  // Every pointer into the buffer goes through g_rx_buf; g_rx_slow and g_rx_bvh take the root from the low 12 bits.
  "inline ulong g_rx_base(constant gpuEnv &w) { return ((constant ulong *)&w)[14]; }\n"
  "inline ulong g_rx_buf(ulong rt) { return rt & ~0xffful; }\n"
  // The slots of the twins holding the first and the last byte of [e, e + n) in the latched version (-1: none; the
  // second only when the access straddles a 256 B boundary into another twin, xn_rt_find_span).
  "inline void g_rx_find2(ulong rt, ulong e, uint n, thread int *f) {\n"
  "  ulong b = g_rx_buf(rt);\n"
  "  xn_rt_find_span((device const uint *)(b + " RX_STR(XN_RT_NODE_OFF_N) "ul), (device const ushort *)(b + " RX_STR(XN_RT_LEAF_OFF_N) "ul),\n"
  "                  (device const ushort *)(b + " RX_STR(XN_RT_SUB_OFF_N) "ul), (device const XnRtTwin *)(b + " RX_STR(XN_RT_ENT_OFF_N) "ul), uint(rt) & 0xfffu, e, n, f);\n"
  "}\n"
  // The aperture VA a read of t reaches (bands 0..3 redirected by addr_hi as g_host_32bit does), or ~0ul.
  "inline ulong g_rx_eva(ulong t, constant gpuEnv &w) {\n"
  "#ifdef CODE\n"
  "  if ((t >> 40 & 0xfful) == 0xc5ul) return ~0ul;\n"
  "#endif\n"
  "  t &= 0xfffffffffful;\n"
  "  uint band = uint(t >> 30);\n"
  "  if (band < 4u) {\n"
  "    if (t < 0x1000ul) return ~0ul;\n"
  "    bool is_samp = (w.addr_hi[1] != 0u && w.pad1 != 0u && uint(t) >= w.pad1 && (uint(t) - w.pad1) < 0x10000u);\n"
  "    t |= ulong(is_samp ? w.addr_hi[1] : w.addr_hi[0]) << 32;\n"
  "    if ((t >> 40) != 0ul) return ~0ul;\n"
  "    band = uint(t >> 30);\n"
  "  }\n"
  "  return (band - 512u) < 508u ? t : ~0ul;\n"
  "}\n"
  // Page p's bit. The summary word is voted: the first active lane loads it, all take it by broadcast, a lane whose
  // word differs loads its own. Reads have no side effects, so a fragment helper lane may lead.
  "inline bool g_rx_bit(device const uint *R, ulong e) {\n"
  "  uint pg = e == ~0ul ? ~0u : uint((e - 0x8000000000ul) >> 12);\n"
  "  uint wi = pg == ~0u ? ~0u : pg >> 10;\n"
  "  uint l = simd_broadcast_first(wi);\n"
  "  uint v = 0u;\n"
  "  if (simd_is_first() && l != ~0u) v = R[64u + l];\n"
  "  v = simd_broadcast_first(v);\n"
  "  if (wi == ~0u) return false;\n"
  "  uint sw = wi == l ? v : R[64u + wi];\n"
  "  if (((sw >> ((pg >> 5) & 31u)) & 1u) == 0u) return false;\n"
  "  return ((R[64u + 130048u + (pg >> 5)] >> (pg & 31u)) & 1u) != 0u;\n"
  "}\n"
  "inline bool g_rx_hit(ulong va, uint span, ulong rt, constant gpuEnv &w) {\n"
  "  device const uint *R = (device const uint *)g_rx_buf(rt);\n"
  "  ulong e0 = g_rx_eva(va, w), e1 = g_rx_eva(va + ulong(span - 1u), w);\n"
  "  bool h = g_rx_bit(R, e0);\n"
  "  if ((e1 >> 12) != (e0 >> 12)) h = g_rx_bit(R, e1) || h;\n"
  "  return h;\n"
  "}\n"
  "inline void g_rx_count(device uint *H, uint k, uint x) { uint s = simd_sum(x); if (simd_is_first() && s != 0u) atomic_fetch_add_explicit((device atomic_uint *)(H + k), s, memory_order_relaxed); }\n"
  // The slow path: m[0..4] = the memory words of the 4-aligned span of [e, e + n) (n <= 16) as the site loaded them;
  // on return, LIVE: the guest bytes from the twin; SHADOW: unchanged. Counts, and samples mismatches.
  "__attribute__((noinline)) static void g_rx_slow(ulong e, uint n, thread uint *m, ulong rt) {\n"
  "  device uint *H = (device uint *)g_rx_buf(rt);\n"
  "  device const XnRtTwin *E = (device const XnRtTwin *)(g_rx_buf(rt) + " RX_STR(XN_RT_ENT_OFF_N) "ul);\n"
  "  int f[2] = {-1, -1};\n"
  "  if (e != ~0ul) g_rx_find2(rt, e, n, f);\n"
  "  if (f[1] == f[0]) f[1] = -1;\n"
  "  uint rounds = 0u, mis = 0u, id = 0u, out[5] = {m[0], m[1], m[2], m[3], m[4]};\n"
  "  for (uint j = 0u; j < 2u; j++) {\n"  // a straddle: the second twin's bytes over the first's
  "    if (f[j] < 0) continue;\n"
  "    device const XnRtTwin *t = E + f[j];\n"
  "    uint in[5] = {out[0], out[1], out[2], out[3], out[4]};\n"
  "    rounds = max(rounds, xn_rt_gather(t, e - t->va, n, in, out));\n"
  "    id = t->id;\n"
  "  }\n"
  "  if (rounds != 0u) {\n"
  "    uint q0 = uint(e & 3ul);\n"
  "    for (uint q = q0; q < q0 + n; q++) if (((out[q >> 2] ^ m[q >> 2]) >> (8u * (q & 3u)) & 0xffu) != 0u) mis = 1u;\n"
  "    if (mis != 0u) {\n"
  "      uint k = atomic_fetch_add_explicit((device atomic_uint *)(H + 9), 1u, memory_order_relaxed);\n"
  "      if (k < 256u) {\n"
  "        device XnRtSample *s = (device XnRtSample *)(g_rx_buf(rt) + " RX_STR(XN_RT_SAMPLE_OFF_N) "ul) + k;\n"
  "        s->va = e; s->id = id; s->nbytes = n; s->round = rounds;\n"
  "        for (uint j = 0u; j < 4u; j++) { s->twin[j] = out[j]; s->mem[j] = m[j]; }\n"
  "      }\n"
  "    }\n"
  "    if (H[48] == 1u) for (uint j = 0u; j < 5u; j++) m[j] = out[j];\n"
  "  }\n"
  "  g_rx_count(H, 2u, 1u);\n"
  "  g_rx_count(H, 3u, rounds != 0u ? 1u : 0u);\n"
  "  g_rx_count(H, 4u, f[0] < 0 && f[1] < 0 ? 1u : 0u);\n"
  "  g_rx_count(H, 5u, mis);\n"
  "  g_rx_count(H, 6u, rounds > 1u ? 1u : 0u);\n"
  "  g_rx_count(H, 7u, rounds > 4u ? 1u : 0u);\n"
  "  g_rx_count(H, 10u, rounds != 0u ? n : 0u);\n"
  "}\n"
  // n dwords at va + k * step, each loaded by the site iff 4k + 4 <= room; r: what it loaded (dwords past n: ignored).
  "__attribute__((noinline)) static uint4 g_rx_v(ulong va, uint step, uint n, uint room, uint4 r, constant gpuEnv &w) {\n"
  "  ulong rt = g_rx_base(w);\n"
  "  if (rt == 0ul) return r;\n"
  "  uint nn = min(n, room >> 2);\n"
  "  if (nn == 0u) return r;\n"
  "  va &= ~3ul;\n"
  "  if (!g_rx_hit(va, step == 4u ? 4u * nn : (nn - 1u) * step + 4u, rt, w)) return r;\n"
  "  if (step == 4u) {\n"
  "    uint m[5] = {r.x, r.y, r.z, r.w, 0u};\n"
  "    g_rx_slow(g_rx_eva(va, w), 4u * nn, m, rt);\n"
  "    return uint4(m[0], nn > 1u ? m[1] : r.y, nn > 2u ? m[2] : r.z, nn > 3u ? m[3] : r.w);\n"
  "  }\n"
  "  for (uint k = 0u; k < nn; k++) {\n"
  "    uint m[5] = {r[k], 0u, 0u, 0u, 0u};\n"
  "    g_rx_slow(g_rx_eva(va + ulong(k) * ulong(step), w), 4u, m, rt);\n"
  "    r[k] = m[0];\n"
  "  }\n"
  "  return r;\n"
  "}\n"
  // A constant-buffer load (s_buffer_load): dword k was loaded iff g_dot(d, o, k).
  "__attribute__((noinline)) static uint4 g_rx_sb(uint4 d, uint o, uint n, ulong va, uint4 r, constant gpuEnv &w) {\n"
  "  uint k = 0u;\n"
  "  while (k < n && g_dot(d, o, k) != 0u) k++;\n"
  "  return g_rx_v(va, 4u, n, 4u * k, r, w);\n"
  "}\n"
  // A byte or short (nb 1|2) at va; r as the site produced it (sign-extended when sgn); ok: the site loaded it.
  "__attribute__((noinline)) static uint g_rx_s(ulong va, uint nb, uint sgn, bool ok, uint r, constant gpuEnv &w) {\n"
  "  ulong rt = g_rx_base(w);\n"
  "  if (rt == 0ul || !ok) return r;\n"
  "  if (!g_rx_hit(va, nb, rt, w)) return r;\n"
  "  ulong e = g_rx_eva(va, w);\n"
  "  uint mask = nb == 1u ? 0xffu : 0xffffu, sh = 8u * uint(va & 3ul);\n"
  "  ulong v = ulong(r & mask) << sh;\n"
  "  uint m[5] = {uint(v), uint(v >> 32), 0u, 0u, 0u};\n"
  "  g_rx_slow(e, nb, m, rt);\n"
  "  uint x = uint(((ulong(m[1]) << 32) | ulong(m[0])) >> sh) & mask;\n"
  "  if (sgn != 0u) x = nb == 1u ? uint(int(x << 24) >> 24) : uint(int(x << 16) >> 16);\n"
  "  return x;\n"
  "}\n"
  // BVH node / HW-RT candidate reads: check only (A-BVH-NOT-TWIN). Bytes inside an entry count XN_RT_H_BVH (fail loud).
  "__attribute__((noinline)) static void g_rx_bvh(ulong va, uint span, constant gpuEnv &w) {\n"
  "  ulong rt = g_rx_base(w);\n"
  "  if (rt == 0ul || !g_rx_hit(va, span, rt, w)) return;\n"
  "  device uint *H = (device uint *)g_rx_buf(rt);\n"
  "  ulong e0 = g_rx_eva(va, w), e1 = g_rx_eva(va + ulong(span - 1u), w);\n"
  "  int f[2] = {-1, -1}, g[2] = {-1, -1};\n"
  "  if (e0 != ~0ul) g_rx_find2(rt, e0, 1u, f);\n"
  "  if (e1 != ~0ul) g_rx_find2(rt, e1, 1u, g);\n"
  "  bool in = f[0] >= 0 || g[0] >= 0;\n"
  "  if (in) atomic_fetch_add_explicit((device atomic_uint *)(H + 8), 1u, memory_order_relaxed);\n"
  "}\n";
// Formatted loads (load_format, typed buffers, vertex fetch): on a hit the raw element is read again from memory, the
// twin bytes gathered, and in LIVE mode the generic conversion of g_fetch (formats.metal) reruns on them.
static const char rxFormats[] =
  "inline uint4 g_rx_conv(uint format, uint sel, uint4 raw, uint want) {\n"
  "  uint2 f = g_format(format);\n"
  "  bool whole = f.y == 4u || f.y == 5u;\n"
  "  uint4 v = 0u, c = g_split(f.x, raw), bits = g_formatBits(f.x);\n"
  "  for (uint k = 0; k < 4u; k++) v[k] = g_decode1(c[k], bits[k], f.y);\n"
  "  if (!bits.w) v.w = whole ? 1u : 0x3f800000u;\n"
  "  return uint4(g_select(sel & 7u, v, whole), want > 1u ? g_select(sel >> 3 & 7u, v, whole) : 0u, want > 2u ? g_select(sel >> 6 & 7u, v, whole) : 0u, want > 3u ? g_select(sel >> 9 & 7u, v, whole) : 0u);\n"
  "}\n"
  // 1: LIVE and the twin answered: raw holds the element's guest bytes.
  "inline uint g_rx_raw(uint format, Buf b, thread uint4 &raw, ulong rt, constant gpuEnv &w) {\n"
  "  uint n = g_formatBytes(g_format(format).x);\n"
  "  if (n == 0u || !(b.first || n <= b.room)) return 0u;\n"
  "  uint nd = (n + 3u) >> 2;\n"
  "  if (!g_rx_hit(b.at, b.step == 4u ? n : (nd - 1u) * b.step + 4u, rt, w)) return 0u;\n"
  "  device uint *H = (device uint *)g_rx_buf(rt);\n"
  "  if (n < 4u) {\n"
  "    ulong a = n == 1u ? b.at : (b.at & ~1ul);\n"
  "    uint x = n == 1u ? uint(*(device const uchar *)g_host(a, w)) : uint(*(device const ushort *)g_host(a, w));\n"
  "    ulong v = ulong(x) << (8u * uint(a & 3ul));\n"
  "    uint m[5] = {uint(v), uint(v >> 32), 0u, 0u, 0u};\n"
  "    g_rx_slow(g_rx_eva(a, w), n, m, rt);\n"
  "    raw.x = uint(((ulong(m[1]) << 32) | ulong(m[0])) >> (8u * uint(a & 3ul))) & (n == 1u ? 0xffu : 0xffffu);\n"
  "  } else if (b.step == 4u) {\n"
  "    uint m[5] = {0u, 0u, 0u, 0u, 0u};\n"
  "    for (uint k = 0u; k < nd; k++) m[k] = g_word(b.at + 4ul * k, w);\n"
  "    g_rx_slow(g_rx_eva(b.at & ~3ul, w), n, m, rt);\n"
  "    raw = uint4(m[0], m[1], m[2], m[3]);\n"
  "  } else {\n"
  "    for (uint k = 0u; k < nd; k++) { uint m[5] = {g_word(b.at + k * b.step, w), 0u, 0u, 0u, 0u}; g_rx_slow(g_rx_eva((b.at + k * b.step) & ~3ul, w), 4u, m, rt); raw[k] = m[0]; }\n"
  "  }\n"
  "  return H[48] == 1u ? 1u : 0u;\n"
  "}\n"
  "__attribute__((noinline)) static uint4 g_rx_f(uint format, uint sel, Buf b, uint want, uint4 r, constant gpuEnv &w) {\n"
  "  ulong rt = g_rx_base(w);\n"
  "  if (rt == 0ul) return r;\n"
  "  uint4 raw = 0u;\n"
  "  return g_rx_raw(format, b, raw, rt, w) != 0u ? g_rx_conv(format, sel, raw, want) : r;\n"
  "}\n"
  "__attribute__((noinline)) static uint2 g_rx_f16_4(uint format, uint sel, Buf b, uint2 r, constant gpuEnv &w) {\n"
  "  ulong rt = g_rx_base(w);\n"
  "  if (rt == 0ul) return r;\n"
  "  uint4 raw = 0u;\n"
  "  if (g_rx_raw(format, b, raw, rt, w) == 0u) return r;\n"
  "  uint4 q = g_rx_conv(format, sel, raw, 4u);\n"
  "  if (g_fmt_cls(format) == 0u) return as_type<uint2>(half4(as_type<float4>(q)));\n"
  "  return uint2((q.x & 0xffffu) | ((q.y & 0xffffu) << 16), (q.z & 0xffffu) | ((q.w & 0xffffu) << 16));\n"
  "}\n"
  "__attribute__((noinline)) static uint g_rx_f16_2(uint format, uint sel, Buf b, uint r, constant gpuEnv &w) {\n"
  "  ulong rt = g_rx_base(w);\n"
  "  if (rt == 0ul) return r;\n"
  "  uint4 raw = 0u;\n"
  "  if (g_rx_raw(format, b, raw, rt, w) == 0u) return r;\n"
  "  uint4 q = g_rx_conv(format, sel, raw, 2u);\n"
  "  if (g_fmt_cls(format) == 0u) return as_type<uint>(half2(as_type<float2>(q.xy)));\n"
  "  return (q.x & 0xffffu) | ((q.y & 0xffffu) << 16);\n"
  "}\n";

// RX_M_FMTCOLD (candidate fix for the runtime ICE on mesh stages with ~70 formatted-load sites): the per-site formatted
// helpers keep only the format size, the room test and the page check; the raw re-read, the slow path and the generic
// format decode move into ONE non-inlined cold function, called only on a hit.
static const char rxFormatsCold[] =
  "inline uint4 g_rx_conv(uint format, uint sel, uint4 raw, uint want) {\n"
  "  uint2 f = g_format(format);\n"
  "  bool whole = f.y == 4u || f.y == 5u;\n"
  "  uint4 v = 0u, c = g_split(f.x, raw), bits = g_formatBits(f.x);\n"
  "  for (uint k = 0; k < 4u; k++) v[k] = g_decode1(c[k], bits[k], f.y);\n"
  "  if (!bits.w) v.w = whole ? 1u : 0x3f800000u;\n"
  "  return uint4(g_select(sel & 7u, v, whole), want > 1u ? g_select(sel >> 3 & 7u, v, whole) : 0u, want > 2u ? g_select(sel >> 6 & 7u, v, whole) : 0u, want > 3u ? g_select(sel >> 9 & 7u, v, whole) : 0u);\n"
  "}\n"
  // form 0: uint4 result; 4: d16 x4 in .xy; 2: d16 x2 in .x. Returns r unless LIVE and the twin answered.
  "__attribute__((noinline)) static uint4 g_rx_fcold(uint format, uint sel, uint want, uint form, Buf b, uint4 r, ulong rt, constant gpuEnv &w) {\n"
  "  uint n = g_formatBytes(g_format(format).x), nd = (n + 3u) >> 2;\n"
  "  device uint *H = (device uint *)g_rx_buf(rt);\n"
  "  uint4 raw = 0u;\n"
  "  if (n < 4u) {\n"
  "    ulong a = n == 1u ? b.at : (b.at & ~1ul);\n"
  "    uint x = n == 1u ? uint(*(device const uchar *)g_host(a, w)) : uint(*(device const ushort *)g_host(a, w));\n"
  "    ulong v = ulong(x) << (8u * uint(a & 3ul));\n"
  "    uint m[5] = {uint(v), uint(v >> 32), 0u, 0u, 0u};\n"
  "    g_rx_slow(g_rx_eva(a, w), n, m, rt);\n"
  "    raw.x = uint(((ulong(m[1]) << 32) | ulong(m[0])) >> (8u * uint(a & 3ul))) & (n == 1u ? 0xffu : 0xffffu);\n"
  "  } else if (b.step == 4u) {\n"
  "    uint m[5] = {0u, 0u, 0u, 0u, 0u};\n"
  "    for (uint k = 0u; k < nd; k++) m[k] = g_word(b.at + 4ul * k, w);\n"
  "    g_rx_slow(g_rx_eva(b.at & ~3ul, w), n, m, rt);\n"
  "    raw = uint4(m[0], m[1], m[2], m[3]);\n"
  "  } else {\n"
  "    for (uint k = 0u; k < nd; k++) { uint m[5] = {g_word(b.at + k * b.step, w), 0u, 0u, 0u, 0u}; g_rx_slow(g_rx_eva((b.at + k * b.step) & ~3ul, w), 4u, m, rt); raw[k] = m[0]; }\n"
  "  }\n"
  "  if (H[48] != 1u) return r;\n"
  "  uint4 q = g_rx_conv(format, sel, raw, form == 0u ? want : form);\n"
  "  if (form == 0u) return q;\n"
  "  if (form == 4u) return uint4(g_fmt_cls(format) == 0u ? as_type<uint2>(half4(as_type<float4>(q))) : uint2((q.x & 0xffffu) | ((q.y & 0xffffu) << 16), (q.z & 0xffffu) | ((q.w & 0xffffu) << 16)), 0u, 0u);\n"
  "  return uint4(g_fmt_cls(format) == 0u ? as_type<uint>(half2(as_type<float2>(q.xy))) : (q.x & 0xffffu) | ((q.y & 0xffffu) << 16), 0u, 0u, 0u);\n"
  "}\n"
  "inline bool g_rx_fhit(uint format, Buf b, ulong rt, constant gpuEnv &w) {\n"
  "  uint n = g_formatBytes(g_format(format).x);\n"
  "  if (n == 0u || !(b.first || n <= b.room)) return false;\n"
  "  uint nd = (n + 3u) >> 2;\n"
  "  return g_rx_hit(b.at, b.step == 4u ? n : (nd - 1u) * b.step + 4u, rt, w);\n"
  "}\n"
  "__attribute__((noinline)) static uint4 g_rx_f(uint format, uint sel, Buf b, uint want, uint4 r, constant gpuEnv &w) {\n"
  "  ulong rt = g_rx_base(w);\n"
  "  if (rt == 0ul || !g_rx_fhit(format, b, rt, w)) return r;\n"
  "  return g_rx_fcold(format, sel, want, 0u, b, r, rt, w);\n"
  "}\n"
  "__attribute__((noinline)) static uint2 g_rx_f16_4(uint format, uint sel, Buf b, uint2 r, constant gpuEnv &w) {\n"
  "  ulong rt = g_rx_base(w);\n"
  "  if (rt == 0ul || !g_rx_fhit(format, b, rt, w)) return r;\n"
  "  return g_rx_fcold(format, sel, 4u, 4u, b, uint4(r, 0u, 0u), rt, w).xy;\n"
  "}\n"
  "__attribute__((noinline)) static uint g_rx_f16_2(uint format, uint sel, Buf b, uint r, constant gpuEnv &w) {\n"
  "  ulong rt = g_rx_base(w);\n"
  "  if (rt == 0ul || !g_rx_fhit(format, b, rt, w)) return r;\n"
  "  return g_rx_fcold(format, sel, 2u, 2u, b, uint4(r, 0u, 0u, 0u), rt, w).x;\n"
  "}\n";

// The counting form (XNATIVE_READTHROUGH=count, 10_RT_GPU.md cost analysis): each read site makes one call that counts the
// lanes executing it per kind (header words 16 + 2k, 64-bit) and per size bin of the buffer descriptor it reads through
// (words 32 + 2b: <=4 KiB, 64 KiB, 1 MiB, 16 MiB, 256 MiB, 4 GiB, larger, no descriptor), simd-reduced. No check.
static const char rxCountText[] =
  "inline void g_rx_add64(device atomic_uint *p, uint x) { uint o = atomic_fetch_add_explicit(p, x, memory_order_relaxed); if (o + x < o) atomic_fetch_add_explicit(p + 1, 1u, memory_order_relaxed); }\n"
  "__attribute__((noinline)) static void g_rx_cnt(uint kind, uint4 d, uint hasd, constant gpuEnv &w) {\n"
  "  ulong rt = ((constant ulong *)&w)[14];\n"
  "  if (rt == 0ul) return;\n"
  "  uint stride = d.y >> 16 & 0x3fffu;\n"
  "  ulong bytes = stride ? ulong(stride) * ulong(d.z) : ulong(d.z);\n"
  "  uint bin = hasd == 0u ? 7u : bytes <= 4096ul ? 0u : bytes <= 65536ul ? 1u : bytes <= 1048576ul ? 2u : bytes <= 16777216ul ? 3u : bytes <= 268435456ul ? 4u : bytes <= 4294967296ul ? 5u : 6u;\n"
  "  device atomic_uint *H = (device atomic_uint *)(rt & ~0xffful);\n"  // the root rides in the low 12 bits (no g_rx_buf here)
  "  uint n = simd_sum(1u);\n"
  "  if (simd_is_first()) g_rx_add64(H + 16u + 2u * kind, n);\n"
  "  for (uint b = 0u; b < 8u; b++) { uint nb = simd_sum(bin == b ? 1u : 0u); if (simd_is_first() && nb != 0u) g_rx_add64(H + 32u + 2u * b, nb); }\n"
  "}\n";
// (v-c) XNATIVE_READTHROUGH=desc: once per hoisted buffer descriptor, the bytes of its range if no page of it has a bit
// (xn_rt_range_clean, the shared C/MSL scan), else 0; accesses through it whose bytes lie in that range skip the check.
// Ranges over RX_DESC_MAX (16 MiB: e.g. the 4 GiB bindless views) return 0 and keep the per-access check.
static const char rxDescText[] =
  "__attribute__((noinline)) static ulong g_rx_clean(uint4 d, constant gpuEnv &w) {\n"
  "  ulong rt = g_rx_base(w);\n"
  "  uint stride = d.y >> 16 & 0x3fffu;\n"
  "  ulong n = stride ? ulong(stride) * ulong(d.z) : ulong(d.z);\n"
  "  if (rt == 0ul) return 0xfffffffffffffffful;\n"
  "  if (n == 0ul || n > 16777216ul) return 0ul;\n"
  "  ulong base = as_type<ulong>(uint2(d.x, d.y & 0xffffu));\n"
  "  ulong e0 = g_rx_eva(base, w), e1 = g_rx_eva(base + n - 1ul, w);\n"
  "  if (e0 == ~0ul || e1 == ~0ul || e1 - e0 != n - 1ul) return 0ul;\n"
  "  return xn_rt_range_clean((device const uint *)g_rx_buf(rt), e0, n) != 0u ? n : 0ul;\n"
  "}\n";
// POISON-COMPARE (XNATIVE_READTHROUGH=poison, 10_RT_GPU.md §14-15): a read site compares the bits it loaded with
// XN_RT_POISON (xn_rt_pslot, inline: 1..4 compares) and ORs the result into rxh_. The read sites of a basic block form
// clusters of at most 8 slots: scalar loads (wave-uniform), vector dword and 16-bit loads, and formatted loads (their
// rule reads the raw element: g_rx_fpoison). A cluster stays open across instructions that do not touch a slot's
// registers (ALU, waits, other loads); it closes before the first one that does, before a store or a branch, and at the
// block end, with ONE cold branch: in it each slot whose own rule hits runs the full check straight into its registers
// (g_rx_v / g_rx_s / g_rx_f: bitmap, slow path; SGPRs through simd_broadcast_first, so they stay uniform), then
// one counting call (g_rx_pcl: the entry and the slots that hit). No per-slot marshalling: the slot's VA, step/room and format word are locals. A vector slot
// is valid in the lanes that loaded it (rxm_ bit), so a fixup outside the exec guard never touches another lane.
// Vertex-table loads and vector loads in dual-lane code check at the site (one cold branch each); BVH reads keep the
// bitmap check. An 8-bit load compares its byte against the sentinel's byte at its address parity (kind 3).
// rxdJ_: step | min(room, 0xffff) << 16; rxeJ_ (formatted): format | sel << 8 | want << 20 | form << 24
// (0 uint4, 1 d16 x4, 2 d16 x2) | first << 28.
static const char rxPoisonText[] =
  // the bytes an s_buffer_load of n dwords at o loaded (g_rx_sb's rule: dword k iff g_dot(d, o, k))
  "inline uint g_rx_sbroom(uint4 d, uint o, uint n) { uint k = 0u; while (k < n && g_dot(d, o, k) != 0u) k++; return 4u * k; }\n"
  // a cold cluster entry and the slots of it whose own rule hit (header words 11, 12). Measured: the front end is much
  // slower without this call in every cold block (678409b4 3.4x vs 1.7x off), so it stays
  "__attribute__((noinline)) static void g_rx_pcl(uint hits, constant gpuEnv &w) {\n"
  "  ulong rt = g_rx_base(w);\n"
  "  if (rt == 0ul) return;\n"
  "  device uint *H = (device uint *)g_rx_buf(rt);\n"
  "  g_rx_count(H, 11u, 1u);\n"
  "  if (hits != 0u) atomic_fetch_add_explicit((device atomic_uint *)(H + 12), hits, memory_order_relaxed);\n"
  "}\n";
_Static_assert(XN_RT_POISON == 0x7fd37fd3u, "rxPoisonFmtText spells the sentinel out");
// The formatted rule: the raw words the fetch reads (g_fetch / g_fetchD: nothing unless b.first or the element is in
// room; 2 bytes: the half at b.at & ~1; 4..16 bytes: the words at b.at + k * b.step, k < n / 4, contiguous when the
// step is 4: then the first byte's and the last byte's words cover the at most two pages); 1 byte: the byte against
// the sentinel's byte at its parity (0xd3 even, 0x7f odd).
static const char rxPoisonFmtText[] =
  "inline uint g_rx_fpoison(uint format, Buf b, constant gpuEnv &w) {\n"
  "  uint n = g_formatBytes(g_format(format).x);\n"
  "  if (n == 0u || !(b.first || n <= b.room)) return 0u;\n"
  "  if (n == 1u) return uint(*(device const uchar *)g_host(b.at, w)) == ((b.at & 1ul) != 0ul ? 0x7fu : 0xd3u) ? 1u : 0u;\n"
  "  if (n == 2u) return uint(*(device const ushort *)g_host(b.at & ~1ul, w)) == 0x7fd3u ? 1u : 0u;\n"
  "  if (b.step == 4u) return (g_word(b.at, w) == 0x7fd37fd3u || g_word(b.at + ulong(n - 1u), w) == 0x7fd37fd3u) ? 1u : 0u;\n"
  "  uint h = 0u;\n"
  "  for (uint k = 0u; k < n / 4u; k++) h |= g_word(b.at + k * b.step, w) == 0x7fd37fd3u ? 1u : 0u;\n"
  "  return h;\n"
  "}\n"
  // the formatted slot's fetch and its rule in ONE call (#760: a second call per formatted site in the hot path and a
  // re-test call in the cold block took the AGX backend from 75 s to over 840 s; this form 125 s)
  "struct FP_ { uint4 v; uint p; };\n"
  "__attribute__((noinline)) static FP_ g_fetchDP(uint format, uint sel, Buf b, uint want, constant gpuEnv &w) {\n"
  "  FP_ o; o.v = g_fetchD(format, sel, b, want, w); o.p = g_rx_fpoison(format, b, w); return o;\n"
  "}\n";
// The poison helpers (after the formats text when the stage has formatted loads: g_rx_f).
static void rxPoisonEmit(C *c, Text *t) {
  textAdd(t, "%s%s", rxPoisonText, c->usesFormats ? rxPoisonFmtText : "");
}
enum { RXC_SMEM, RXC_SBUF, RXC_MUBUF, RXC_GLOBAL, RXC_VFETCH, RXC_BVH, RXC_FMT };
// The counting call for a site of count kind k (RXC_*); desc: the uint4 descriptor expression, or NULL.
static void rxCnt(C *c, int lane, unsigned k, const char *desc) {
  const char *s = tmp(c, "g_rx_cnt(%uu, %s, %uu, WINDOW);", k, desc ? desc : "uint4(0u)", desc ? 1u : 0u);
  if (lane) emitLane(c, "%s", s);
  else emit(c, "%s", s);
}

// The helper text: the shared types and decode, the texel reader, the check and slow path, and (formats) the
// formatted-load helpers. Called after memory.metal (Buf, g_word, g_dot) and formats.metal are in.
// Every occurrence of `from` in `s` replaced (heap string).
static char *rxSub(char *s, const char *from, const char *to) {
  size_t lf = strlen(from), lt = strlen(to), n = 0;
  for (const char *q = s; (q = strstr(q, from)); q += lf) n++;
  char *o = malloc(strlen(s) + n * (lt > lf ? lt - lf : 0) + 1), *w = o;
  const char *r = s;
  for (const char *q; (q = strstr(r, from)); r = q + lf) { memcpy(w, r, (size_t)(q - r)); w += q - r; memcpy(w, to, lt); w += lt; }
  strcpy(w, r);
  free(s);
  return o;
}
void rxEmitHelpers(C *c, Text *t) {
  if (!c->readthrough || !c->usesRx) return;
  if (c->rxCount) { textAdd(t, "%s", rxCountText); return; }
  if (!(c->rxMode & ~(uint32_t)(RX_M_TAG | RX_M_DESC | RX_M_POISON))) {  // the shipped variant (descriptor-level, poison forms)
    textAdd(t, "%s%s\n%s%s\n%s\n%s", rxHead, rxTypes, rxMid, rxFuncs, rxTree, rxCore);
    if (c->usesFormats) textAdd(t, "%s", rxFormats);
    if (c->rxMode & RX_M_DESC) textAdd(t, "%s", rxDescText);
    if (c->rxMode & RX_M_POISON) rxPoisonEmit(c, t);
    return;
  }
  // Bisection variants (gpuOptions.rx_mode): the same text with the vote, the slow path or the noinline changed.
  char *core = strdup(rxCore), *fmt = strdup(c->usesFormats ? ((c->rxMode & RX_M_FMTCOLD) ? rxFormatsCold : rxFormats) : "");
  if (c->rxMode & RX_M_NOVOTE)
    core = rxSub(core, "  uint l = simd_broadcast_first(wi);\n  uint v = 0u;\n  if (simd_is_first() && l != ~0u) v = R[64u + l];\n  v = simd_broadcast_first(v);\n  if (wi == ~0u) return false;\n  uint sw = wi == l ? v : R[64u + wi];\n",
                 "  if (wi == ~0u) return false;\n  uint sw = R[64u + wi];\n");
  if (c->rxMode & RX_M_NOSLOW)
    core = rxSub(core, "static void g_rx_slow(ulong e, uint n, thread uint *m, ulong rt) {\n",
                 "static void g_rx_slow(ulong e, uint n, thread uint *m, ulong rt) {\n  (void)e; (void)n; (void)m; atomic_fetch_add_explicit((device atomic_uint *)g_rx_buf(rt) + 2, 1u, memory_order_relaxed);\n}\n__attribute__((unused)) static void g_rx_slow_unused(ulong e, uint n, thread uint *m, ulong rt) {\n");
  if (c->rxMode & RX_M_NOSIMD) {  // no simd_* anywhere: per-lane summary load, per-lane counter atomics
    core = rxSub(core, "  uint l = simd_broadcast_first(wi);\n  uint v = 0u;\n  if (simd_is_first() && l != ~0u) v = R[64u + l];\n  v = simd_broadcast_first(v);\n  if (wi == ~0u) return false;\n  uint sw = wi == l ? v : R[64u + wi];\n",
                 "  if (wi == ~0u) return false;\n  uint sw = R[64u + wi];\n");
    core = rxSub(core, "{ uint s = simd_sum(x); if (simd_is_first() && s != 0u) atomic_fetch_add_explicit((device atomic_uint *)(H + k), s, memory_order_relaxed); }",
                 "{ if (x != 0u) atomic_fetch_add_explicit((device atomic_uint *)(H + k), x, memory_order_relaxed); }");
  }
  if (c->rxMode & RX_M_SLOWSTUB)  // slow path reduced to a write through its thread pointer (keeps the ABI, drops the body)
    core = rxSub(core, "static void g_rx_slow(ulong e, uint n, thread uint *m, ulong rt) {\n",
                 "static void g_rx_slow(ulong e, uint n, thread uint *m, ulong rt) {\n  (void)rt; if (e == 1ul) m[0] = n;\n}\n__attribute__((unused)) static void g_rx_slow_unused(ulong e, uint n, thread uint *m, ulong rt) {\n");
  if (c->rxMode & RX_M_STUB) {  // opaque stubs: same noinline signatures, a non-foldable trivial body (neon V1)
    static const char *const def[][2] = {
      {"static uint4 g_rx_v(ulong va, uint step, uint n, uint room, uint4 r, constant gpuEnv &w) {\n", "va"},
      {"static uint4 g_rx_sb(uint4 d, uint o, uint n, ulong va, uint4 r, constant gpuEnv &w) {\n", "va"},
      {"static uint g_rx_s(ulong va, uint nb, uint sgn, bool ok, uint r, constant gpuEnv &w) {\n", "va"},
      {"static uint4 g_rx_f(uint format, uint sel, Buf b, uint want, uint4 r, constant gpuEnv &w) {\n", "b.at"},
      {"static uint2 g_rx_f16_4(uint format, uint sel, Buf b, uint2 r, constant gpuEnv &w) {\n", "b.at"},
      {"static uint g_rx_f16_2(uint format, uint sel, Buf b, uint r, constant gpuEnv &w) {\n", "b.at"},
      {"static void g_rx_bvh(ulong va, uint span, constant gpuEnv &w) {\n", NULL}};
    for (size_t k = 0; k < sizeof def / sizeof *def; k++) {
      char to[1024], ren[256];
      const char *nm = strstr(def[k][0], "g_rx_");  // the renamed copy keeps the original body (unused)
      snprintf(ren, sizeof ren, "%.*sg_rx_unused_%s", (int)(nm - def[k][0]), def[k][0], nm + 5);
      if (def[k][1])
        snprintf(to, sizeof to, "%s  if ((%s & 0xfffffffful) == 0xdeadbeeful && ((constant ulong *)&w)[14] == 1ul) *(device uint *)(%s) = 0u;\n  return r;\n}\n__attribute__((unused)) %s", def[k][0], def[k][1], def[k][1], ren);
      else
        snprintf(to, sizeof to, "%s  if ((va & 0xfffffffful) == 0xdeadbeeful && ((constant ulong *)&w)[14] == 1ul) *(device uint *)va = span;\n  return;\n}\n__attribute__((unused)) %s", def[k][0], ren);
      core = rxSub(core, def[k][0], to), fmt = rxSub(fmt, def[k][0], to);
    }
  }
  if (c->rxMode & RX_M_RETVAL) {  // V2': no thread pointer across the noinline slow path (an inline wrapper keeps the callers)
    core = rxSub(core, "__attribute__((noinline)) static void g_rx_slow(ulong e, uint n, thread uint *m, ulong rt) {\n",
                 "struct RxW { uint w[5]; };\n__attribute__((noinline)) static RxW g_rx_slow_v(ulong e, uint n, RxW mm, ulong rt) {\n  thread uint *m = mm.w;\n");
    core = rxSub(core, "  g_rx_count(H, 10u, rounds != 0u ? n : 0u);\n}\n",
                 "  g_rx_count(H, 10u, rounds != 0u ? n : 0u);\n  return mm;\n}\n"
                 "inline void g_rx_slow(ulong e, uint n, thread uint *m, ulong rt) { RxW a; for (uint k = 0u; k < 5u; k++) a.w[k] = m[k]; a = g_rx_slow_v(e, n, a, rt); for (uint k = 0u; k < 5u; k++) m[k] = a.w[k]; }\n");
  }
  if (c->rxMode & RX_M_CTX) {  // V4: by-value context for the v/sb/s/bvh helpers (formats keep the env: g_host needs it)
    core = rxSub(core, "inline bool g_rx_hit(ulong va, uint span, ulong rt, constant gpuEnv &w) {\n",
                 "struct RxCtx { ulong rt; uint hi0, hi1, pad1, pad; };\n"
                 "inline RxCtx g_rx_ctx(constant gpuEnv &w) { RxCtx x; x.rt = g_rx_base(w); x.hi0 = w.addr_hi[0]; x.hi1 = w.addr_hi[1]; x.pad1 = w.pad1; x.pad = 0u; return x; }\n"
                 "inline ulong g_rx_base(RxCtx w) { return w.rt; }\n"
                 "inline ulong g_rx_eva(ulong t, RxCtx w) {\n"
                 "#ifdef CODE\n  if ((t >> 40 & 0xfful) == 0xc5ul) return ~0ul;\n#endif\n"
                 "  t &= 0xfffffffffful;\n  uint band = uint(t >> 30);\n  if (band < 4u) {\n    if (t < 0x1000ul) return ~0ul;\n"
                 "    bool is_samp = (w.hi1 != 0u && w.pad1 != 0u && uint(t) >= w.pad1 && (uint(t) - w.pad1) < 0x10000u);\n"
                 "    t |= ulong(is_samp ? w.hi1 : w.hi0) << 32;\n    if ((t >> 40) != 0ul) return ~0ul;\n    band = uint(t >> 30);\n  }\n"
                 "  return (band - 512u) < 508u ? t : ~0ul;\n}\n"
                 "inline bool g_rx_bit(device const uint *R, ulong e);\n"
                 "inline bool g_rx_hit(ulong va, uint span, ulong rt, RxCtx w) {\n  device const uint *R = (device const uint *)g_rx_buf(rt);\n"
                 "  ulong e0 = g_rx_eva(va, w), e1 = g_rx_eva(va + ulong(span - 1u), w);\n  bool h = g_rx_bit(R, e0);\n"
                 "  if ((e1 >> 12) != (e0 >> 12)) h = g_rx_bit(R, e1) || h;\n  return h;\n}\n"
                 "inline bool g_rx_hit(ulong va, uint span, ulong rt, constant gpuEnv &w) {\n");
    static const char *const sig[] = {
      "static uint4 g_rx_v(ulong va, uint step, uint n, uint room, uint4 r, constant gpuEnv &w) {\n",
      "static uint4 g_rx_sb(uint4 d, uint o, uint n, ulong va, uint4 r, constant gpuEnv &w) {\n",
      "static uint g_rx_s(ulong va, uint nb, uint sgn, bool ok, uint r, constant gpuEnv &w) {\n",
      "static void g_rx_bvh(ulong va, uint span, constant gpuEnv &w) {\n"};
    for (size_t k = 0; k < sizeof sig / sizeof *sig; k++) {
      char to[256];
      snprintf(to, sizeof to, "%.*sRxCtx w) {\n", (int)(strlen(sig[k]) - strlen("constant gpuEnv &w) {\n")), sig[k]);
      core = rxSub(core, sig[k], to);
    }
  }
  if (c->rxMode & RX_M_NOEVA)  // fast-path ablation: no bands 0..3 redirect branch in the VA -> aperture step
    core = rxSub(core, "  if (band < 4u) {\n    if (t < 0x1000ul) return ~0ul;\n    bool is_samp = (w.addr_hi[1] != 0u && w.pad1 != 0u && uint(t) >= w.pad1 && (uint(t) - w.pad1) < 0x10000u);\n    t |= ulong(is_samp ? w.addr_hi[1] : w.addr_hi[0]) << 32;\n    if ((t >> 40) != 0ul) return ~0ul;\n    band = uint(t >> 30);\n  }\n", "");
  if (c->rxMode & RX_M_ONEPAGE)  // fast-path ablation: the first page only (no second, divergent bit lookup)
    core = rxSub(core, "  if ((e1 >> 12) != (e0 >> 12)) h = g_rx_bit(R, e1) || h;\n", "  (void)e1;\n");
  if (c->rxMode & RX_M_ONELOAD)  // fast-path ablation: one L1 word load, no summary level, no vote
    core = rxSub(core, "inline bool g_rx_bit(device const uint *R, ulong e) {\n",
                 "inline bool g_rx_bit(device const uint *R, ulong e) {\n  if (e == ~0ul) return false;\n  uint pg1 = uint((e - 0x8000000000ul) >> 12);\n  return ((R[64u + 130048u + (pg1 >> 5)] >> (pg1 & 31u)) & 1u) != 0u;\n}\n__attribute__((unused)) inline bool g_rx_bit_unused(device const uint *R, ulong e) {\n");
  if (c->rxMode & RX_M_INLINE) {
    static const char *const fn[] = {"uint4 g_rx_v(", "uint4 g_rx_sb(", "uint g_rx_s(", "uint4 g_rx_f(", "uint2 g_rx_f16_4(", "uint g_rx_f16_2("};
    for (size_t k = 0; k < sizeof fn / sizeof *fn; k++) {
      char a[96], b[96];
      snprintf(a, sizeof a, "__attribute__((noinline)) static %s", fn[k]);
      snprintf(b, sizeof b, "__attribute__((always_inline)) inline %s", fn[k]);
      core = rxSub(core, a, b), fmt = rxSub(fmt, a, b);
    }
  }
  textAdd(t, "%s%s\n%s%s\n%s\n%s%s", rxHead, rxTypes, rxMid, rxFuncs, rxTree, core, fmt);
  if (c->rxMode & RX_M_POISON) rxPoisonEmit(c, t);
  free(core), free(fmt);
}

// MC2-RT-GPU bisection: is this site (of `kind`, RX_K_*) emitted? Index counts text-pass sites in emission order.
static int rxOn(C *c, uint32_t kind) {
  if (!c->readthrough) return 0;
  if (c->pass != PASS_TEXT) return 1;
  const uint32_t k = c->rxLast = c->rxSite++;
  if (c->rxKinds && !(c->rxKinds & kind)) return 0;
  if (c->rxHi && (k < c->rxLo || k >= c->rxHi)) return 0;
  return 1;
}
// (v-c): the guard that skips the call when the access [at, at + span) lies in its clean descriptor's range.
static const char *rxGuard(C *c, const char *at, const char *span) {
  if (!(c->rxMode & RX_M_DESC) || !c->rxDescName) return "";
  return tmp(c, "if ((%s - %s.base) + ulong(%s) > rx%s) ", at, c->rxDescName, span, c->rxDescName);
}
static const char *rxWin(C *c) { return (c->rxMode & RX_M_CTX) ? "g_rx_ctx(WINDOW)" : "WINDOW"; }
static const char *rxTag(C *c) { return (c->rxMode & RX_M_TAG) && c->pass == PASS_TEXT ? tmp(c, " /*rx#%u*/", c->rxLast) : ""; }
// (v-c): the companion of a hoisted BufDesc `name` (bdN_ / bbdN_): its clean range, or "" when not in desc mode.
const char *rxDescHoist(C *c, const char *name) {
  if (!c->readthrough || c->rxCount || !(c->rxMode & RX_M_DESC)) return "";
  c->usesRx = 1;
  return tmp(c, " const ulong rx%s = g_rx_clean(%s.d, env);", name, name);
}
// ---- POISON-COMPARE ----
static int rxPoison(const C *c) { return (c->rxMode & RX_M_POISON) != 0; }
// The words of `v` (n 1..4: uint, or uint2..4 components) as xn_rt_pslot's r0..r3 arguments.
static const char *rxPWords(C *c, unsigned n, const char *v) {
  if (n == 1) return tmp(c, "%s, 0u, 0u, 0u", v);
  if (n == 2) return tmp(c, "%s.x, %s.y, 0u, 0u", v, v);
  if (n == 3) return tmp(c, "%s.x, %s.y, %s.z, 0u", v, v, v);
  return tmp(c, "%s.x, %s.y, %s.z, %s.w", v, v, v, v);
}
void rxPDest(C *c, unsigned dst) { c->rxVdst = (int)dst, c->rxVdstOp = c->now, c->rxWordOff = 0; }
// The VGPRs an op names (any pass before the text pass records them through vop: the cluster check needs them before
// the op's text is emitted).
void rxPNoteV(C *c, unsigned v) {
  if (c->pass == PASS_TEXT || !c->now || !c->op || v >= 256 || !(c->rxMode & RX_M_POISON)) return;
  if (!c->opV) c->opV = calloc(c->nop, sizeof *c->opV);
  if (c->opV) c->opV[c->now - c->op][v >> 6] |= 1ull << (v & 63);
}
// May the open cluster stay open across c->now (and take its slots)? Only an instruction that touches no slot register:
// an ALU instruction, a wait or hint, or a load (scalar: s_load / s_buffer_load; vector: buffer, typed buffer, global,
// image, LDS reads), none naming a vector slot's VGPR (opV) or using or defining a scalar slot's SGPR (PASS_REGS use and
// def sets), no slot a special register (VCC, M0, EXEC: implicit operands); and the load's slots must fit. Stores,
// atomics, branches, barriers, messages and anything else close it. Clusters close only between instructions (a load's
// registers are written after its sites).
void rxPBefore(C *c) {
  if (!c->rxPn) return;
  const Op *o = c->now;
  const Inst *i = &o->i;
  const char *nm = i->row->name;
  const int e = i->row->enc;
  int ok = 0, need = 0;
  if (e == E_SMEM && (!strncmp(nm, "s_load_dword", 12) || !strncmp(nm, "s_buffer_load_dword", 19))) {
    const char *x = strrchr(nm, 'x');
    const unsigned cnt = x ? (unsigned)atoi(x + 1) : 1;
    ok = 1, need = (int)(cnt <= 4 ? 1 : cnt / 4);
  } else if ((e == E_MUBUF || e == E_MTBUF || e == E_FLAT_GLBL) && strstr(nm, "_load_") && !strstr(nm, "lds")) {
    ok = !c->dual, need = 1;
  } else if ((e == E_MIMG && (!strncmp(nm, "image_sample", 12) || !strncmp(nm, "image_load", 10) || !strncmp(nm, "image_gather", 12))) ||
             (e == E_DS && (!strncmp(nm, "ds_read", 7) || !strncmp(nm, "ds_load", 7)))) {
    ok = 1;
  } else if (e == E_SOPP) {
    ok = !strncmp(nm, "s_waitcnt", 9) || !strcmp(nm, "s_nop") || !strcmp(nm, "s_delay_alu") || !strncmp(nm, "s_clause", 8) || !strncmp(nm, "s_inst_prefetch", 15);
  } else if (e == E_SOP1 || e == E_SOP2 || e == E_SOPC || e == E_SOPK || e == E_VOP1 || e == E_VOP2 || e == E_VOPC || e == E_VOP3 || e == E_VOP3P) {
    ok = !strstr(nm, "movrel") && strncmp(nm, "s_setpc", 7) && strncmp(nm, "s_swappc", 8) && strncmp(nm, "s_getpc", 7) && strncmp(nm, "s_setreg", 8) &&
         strncmp(nm, "s_getreg", 8) && strncmp(nm, "s_rfe", 5) && strncmp(nm, "s_sendmsg", 9);
    // tg64 text pass: consecutive readlanes are lowered as one (the followers skip this check)
    if (c->tg64 && !c->whole && (!strcmp(nm, "v_readfirstlane_b32") || !strcmp(nm, "v_readlane_b32"))) ok = 0;
  }
  if (ok && c->rxPn + need > 8) ok = 0;
  const uint64_t *ov = c->opV ? c->opV[o - c->op] : NULL;
  for (int j = 0; j < c->rxPn && ok; j++)
    for (unsigned r = c->rxP[j].reg; r < c->rxP[j].reg + c->rxP[j].n && ok; r++) {
      if (c->rxP[j].sc) { if (r >= R_VCC || regHas(&o->use, r) || regHas(&o->def, r)) ok = 0; }
      else if (!ov || (ov[r >> 6] >> (r & 63) & 1u)) ok = 0;
    }
  if (!ok) rxPFlush(c);
}
// The open cluster's cold fixup: emitted outside any lane guard; vector slots apply in the lanes that loaded them.
void rxPFlush(C *c) {
  static const char xyzw[] = "xyzw";
  const int ns = c->rxPn;
  if (!ns) return;
  int vec = 0;
  size_t cap = 256 + (size_t)ns * 900, at = 0;
  char *s = malloc(cap);
  // the cold block: per slot (a vector or formatted slot only in the lanes that loaded it) the full check straight into
  // the registers (no marshalling: a direct call per slot, in the cold block only). No per-slot re-test of the rule:
  // #760 (8ae931bd, 4396 cold blocks) built in over 840 s on the AGX backend with the re-tests and 125 s without them
  // (flag w 75 s); the full check of a slot whose rule did not hit returns its words unchanged. rxn_ (header word 12)
  // counts the slots checked in clusters whose rule hit.
  at += (size_t)snprintf(s + at, cap - at, "if (rxh_ != 0u) { rxh_ = 0u; uint rxn_ = 0u;");
  for (int j = 0; j < ns; j++) {
    const unsigned reg = c->rxP[j].reg, n = c->rxP[j].n, sc = c->rxP[j].sc, kind = c->rxP[j].kind, buf = c->rxP[j].buf;
    vec |= !sc;
    const char *r[4];
    for (unsigned k = 0; k < 4; k++) r[k] = k >= n ? "0u" : sc ? tmp(c, "s%u", reg + k) : vop(c, reg + k);
    const char *lane = sc ? "{" : tmp(c, "if ((rxm_ & %uu) != 0u) {", 1u << j);

    const char *step = buf ? tmp(c, "(rxd%d_ & 0xffffu)", j) : "4u", *room = buf ? tmp(c, "(rxd%d_ >> 16)", j) : "0xffffu";
    if (kind == 2u) {
      const char *fs = tmp(c, "(rxe%d_ & 0x7fu), (rxe%d_ >> 8 & 0xfffu)", j, j);
      at += (size_t)snprintf(s + at, cap - at, " { Buf b_; b_.at = rxa%d_; b_.step = rxd%d_ & 0xffffu; b_.room = rxd%d_ >> 16; b_.first = (rxe%d_ >> 28 & 1u) != 0u;"
                             " %s rxn_++;", j, j, j, j, lane);
      if (c->rxP[j].form == 0u) {
        at += (size_t)snprintf(s + at, cap - at, " uint4 t_ = g_rx_f(%s, b_, %uu, uint4(%s, %s, %s, %s), WINDOW);", fs, c->rxP[j].want, r[0], r[1], r[2], r[3]);
        for (unsigned k = 0; k < n; k++) at += (size_t)snprintf(s + at, cap - at, " %s = t_.%c;", r[k], xyzw[k]);
      } else if (c->rxP[j].form == 1u) {
        at += (size_t)snprintf(s + at, cap - at, " uint2 t_ = g_rx_f16_4(%s, b_, uint2(%s, %s), WINDOW); %s = t_.x; %s = t_.y;", fs, r[0], r[1], r[0], r[1]);
      } else {
        at += (size_t)snprintf(s + at, cap - at, " %s = g_rx_f16_2(%s, b_, %s, WINDOW);", r[0], fs, r[0]);
      }
      at += (size_t)snprintf(s + at, cap - at, " } }");
    } else if (kind == 1u || kind == 3u) {
      const unsigned nb = kind == 1u ? 2u : 1u;
      at += (size_t)snprintf(s + at, cap - at, " %s rxn_++; %s = g_rx_s(rxa%d_, %uu, %uu, %uu <= %s, %s, WINDOW); }", lane, r[0], j, nb, c->rxP[j].sgn, nb, room, r[0]);
    } else {
      at += (size_t)snprintf(s + at, cap - at, " %s rxn_++; uint4 t_ = g_rx_v(rxa%d_, %s, %uu, %s, uint4(%s, %s, %s, %s), WINDOW);", lane, j, step, n, room, r[0], r[1],
                             r[2], r[3]);
      // scalar: every lane enters (its rule is uniform) and gets the same words; the broadcast keeps the SGPR uniform
      for (unsigned k = 0; k < n; k++) at += (size_t)snprintf(s + at, cap - at, sc ? " %s = simd_broadcast_first(t_.%c);" : " %s = t_.%c;", r[k], xyzw[k]);
      at += (size_t)snprintf(s + at, cap - at, " }");
    }
  }
  snprintf(s + at, cap - at, " g_rx_pcl(rxn_, WINDOW); }%s", vec ? " rxm_ = 0u;" : "");
  c->rxPn = 0;
  emit(c, "%s", s);
  free(s);
}
// A new slot j (declared once per index in the text pass) for registers reg.. (n words).
static int rxPNew(C *c, unsigned n, unsigned kind, unsigned contig, unsigned sgn, unsigned buf, unsigned sc) {
  if (c->rxPn == 8) refuse(c, "read-through cluster overflow");  // rxPBefore keeps a load's slots in one cluster
  const int j = c->rxPn++;
  if (c->pass == PASS_TEXT && !(c->rxPDecl & 0x100)) { c->rxPDecl |= 0x100; declare(c, "uint rxh_ = 0u, rxm_ = 0u;\n"); }
  if (c->pass == PASS_TEXT && !(c->rxPDecl & (1 << j))) { c->rxPDecl |= 1 << j; declare(c, "ulong rxa%d_ = 0ul; uint rxd%d_ = 0u, rxe%d_ = 0u;\n", j, j, j); }
  c->rxP[j].reg = (unsigned)(c->rxVdst + c->rxWordOff), c->rxP[j].n = n, c->rxP[j].kind = kind, c->rxP[j].contig = contig;
  c->rxP[j].sgn = sgn, c->rxP[j].buf = buf, c->rxP[j].sc = sc, c->rxP[j].want = 0, c->rxP[j].form = 0;
  return j;
}
// A vector dword or 16-bit slot: the VA (and a buffer load's step and room), the lane's valid bit, the rule into rxh_.
static void rxPSlot(C *c, const char *va, int buf, unsigned n, unsigned kind, unsigned contig, unsigned sgn, const char *words) {
  const int j = rxPNew(c, n, kind, contig, sgn, (unsigned)buf, 0u);
  emitLane(c, "rxa%d_ = %s;%s rxm_ = rxm_ | %uu; rxh_ = rxh_ | xn_rt_pslot(%uu, %uu, %uu, %s);%s", j, va, buf ? tmp(c, " rxd%d_ = b.step | (min(b.room, 0xffffu) << 16);", j) : "",
           1u << j, kind, n, contig, words, rxTag(c));
}
// A scalar slot (wave-uniform): the VA (and an s_buffer_load's loaded bytes, `room`) and the rule into rxh_.
static void rxPSlotS(C *c, const char *va, const char *room, unsigned n, unsigned contig, const char *words) {
  const int j = rxPNew(c, n, 0u, contig, 0u, room != NULL, 1u);
  emit(c, "rxa%d_ = %s;%s rxh_ = rxh_ | xn_rt_pslot(0u, %uu, %uu, %s);%s", j, va, room ? tmp(c, " rxd%d_ = 4u | (%s << 16);", j, room) : "", n, contig, words, rxTag(c));
}
// A group of a wide contiguous scalar load (rxSpanG > 1): the hot compare is the load's first word (group 0) or its last
// (the last group); the middle groups only record their slot (the cold block still checks every group by its own rule).
static void rxPSlotSpan(C *c, const char *va, const char *v) {
  const int j = rxPNew(c, 4u, 0u, 1u, 0u, 0u, 1u);
  const int k = c->rxSpanK, g = c->rxSpanG;
  const char *hot = k == 0 ? tmp(c, " rxh_ = rxh_ | xn_rt_pslot(0u, 1u, 1u, %s.x, 0u, 0u, 0u);", v)
                  : k == g - 1 ? tmp(c, " rxh_ = rxh_ | xn_rt_pslot(0u, 1u, 1u, %s.w, 0u, 0u, 0u);", v) : " /*rxspan*/";
  emit(c, "rxa%d_ = %s;%s%s", j, va, hot, rxTag(c));
}
// A formatted slot: the element (Buf b: at, step, room, first), format, dst_sel, want and result form; the rule reads
// the raw element (g_rx_fpoison).
// A fused fetch (rxFFuse) gave the rule's result as fp_.p.
static void rxPSlotF(C *c, const char *f, const char *sel, const char *b, unsigned want, unsigned form, unsigned n) {
  const int j = rxPNew(c, n, 2u, 0u, 0u, 1u, 0u);
  c->rxP[j].want = want, c->rxP[j].form = form;
  const char *p = c->rxFuseOp == c->now ? "fp_.p" : tmp(c, "g_rx_fpoison(%s, q_, WINDOW)", f);
  emitLane(c, "{ Buf q_ = %s; rxa%d_ = q_.at; rxd%d_ = q_.step | (min(q_.room, 0xffffu) << 16); rxe%d_ = (%s) | ((%s) << 8) | %uu | (q_.first ? 0x10000000u : 0u); "
           "rxm_ = rxm_ | %uu; rxh_ = rxh_ | %s; }%s", b, j, j, j, f, sel, want << 20 | form << 24, 1u << j, p, rxTag(c));
}
// `dst = g_rx_v(va, step, n, room, uint4(...), WINDOW)<sel>;` for a vector of `n` (1..4) dwords named `v` of MSL type
// uint (n 1), uint2, uint3 or uint4. lane: emitLane (vector code) or emit (scalar code).
void rxV(C *c, int lane, const char *va, const char *step, unsigned n, const char *room, const char *v) {
  const uint32_t kind = !lane ? RX_K_SMEM : !strncmp(va, "b.at", 4) ? RX_K_MUBUF : !strncmp(va, "(vbt", 4) ? RX_K_VFETCH : RX_K_GLOBAL;
  if (!rxOn(c, kind)) return;
  if (c->rxCount) { c->usesRx = 1; rxCnt(c, lane, kind == RX_K_SMEM ? RXC_SMEM : kind == RX_K_MUBUF ? RXC_MUBUF : kind == RX_K_VFETCH ? RXC_VFETCH : RXC_GLOBAL, kind == RX_K_MUBUF ? c->rxDesc : NULL); return; }
  c->usesRx = 1;
  static const char *const widen[5] = {"", "uint4(%s, 0u, 0u, 0u)", "uint4(%s, 0u, 0u)", "uint4(%s, 0u)", "%s"};
  static const char *const narrow[5] = {"", ".x", ".xy", ".xyz", ""};
  const char *g = kind == RX_K_MUBUF ? rxGuard(c, "b.at", strcmp(step, "4u") ? tmp(c, "(%uu * %s + 4u)", n - 1u, step) : tmp(c, "%uu", 4u * n)) : "";
  if (rxPoison(c) && kind != RX_K_VFETCH) {
    const int own = c->rxVdstOp == c->now;
    // contiguous and wholly loaded: a global or scalar load (a buffer load may be strided or cut by its range)
    const unsigned contig = kind != RX_K_MUBUF;
    const int defer = own && (!lane || !c->dual);
    if (defer && lane) rxPSlot(c, va, kind == RX_K_MUBUF, n, 0u, contig, 0u, rxPWords(c, n, v));
    else if (defer && c->rxSpanG > 1 && n == 4u && contig) rxPSlotSpan(c, va, v);
    else if (defer) rxPSlotS(c, va, NULL, n, contig, rxPWords(c, n, v));
    else g = tmp(c, "if (xn_rt_pslot(0u, %uu, %uu, %s) != 0u) ", n, contig, rxPWords(c, n, v));
    if (own) c->rxWordOff += (int)n;
    if (defer) return;
  }
  const char *s = tmp(c, "%s%s = g_rx_v(%s, %s, %uu, %s, %s, %s)%s;%s", g, v, va, step, n, room, tmp(c, widen[n], v), rxWin(c), narrow[n], rxTag(c));
  if (lane) emitLane(c, "%s", s);
  else emit(c, "%s", s);
}
// s_buffer_load: n (1..4) dwords of `v` at va, offset o into the buffer whose descriptor is `d`.
void rxSb(C *c, const char *d, const char *o, unsigned n, const char *va, const char *v) {
  if (!rxOn(c, RX_K_SBUF)) return;
  if (c->rxCount) { c->usesRx = 1; (void)o, (void)n, (void)va, (void)v; rxCnt(c, 0, RXC_SBUF, d); return; }
  c->usesRx = 1;
  static const char *const widen[5] = {"", "uint4(%s, 0u, 0u, 0u)", "uint4(%s, 0u, 0u)", "uint4(%s, 0u)", "%s"};
  static const char *const narrow[5] = {"", ".x", ".xy", ".xyz", ""};
  if (rxPoison(c) && c->rxVdstOp == c->now) {  // a scalar slot; the words past the range read 0: every word, its loaded bytes
    rxPSlotS(c, va, tmp(c, "g_rx_sbroom(%s, %s, %uu)", d, o, n), n, 0u, rxPWords(c, n, v));
    c->rxWordOff += (int)n;
    return;
  }
  const char *g = rxPoison(c) ? tmp(c, "if (xn_rt_pslot(0u, %uu, 0u, %s) != 0u) ", n, rxPWords(c, n, v)) : rxGuard(c, va, tmp(c, "%uu", 4u * n));
  emit(c, "%s%s = g_rx_sb(%s, %s, %uu, %s, %s, %s)%s;%s", g, v, d, o, n, va, tmp(c, widen[n], v), rxWin(c), narrow[n], rxTag(c));
}
// A byte or short load into `v` (vector code).
void rxS(C *c, const char *va, unsigned nb, int sgn, const char *ok, const char *v) {
  if (!rxOn(c, strstr(va, "b.at") ? RX_K_MUBUF : RX_K_GLOBAL)) return;
  if (c->rxCount) { c->usesRx = 1; (void)nb, (void)sgn, (void)ok, (void)v; rxCnt(c, 1, strstr(va, "b.at") ? RXC_MUBUF : RXC_GLOBAL, strstr(va, "b.at") ? c->rxDesc : NULL); return; }
  c->usesRx = 1;
  const char *g = strstr(va, "b.at") ? rxGuard(c, "b.at", "4u") : "";
  if (rxPoison(c)) {  // 16-bit: its half against the sentinel's; 8-bit: its byte against the sentinel's byte at its parity
    const int own = c->rxVdstOp == c->now;
    const unsigned kind = nb == 2u ? 1u : 3u;
    const char *words = nb == 2u ? rxPWords(c, 1u, v) : tmp(c, "%s, uint(%s) & 1u, 0u, 0u", v, va);
    if (own && !c->dual) { rxPSlot(c, va, strstr(va, "b.at") != NULL, 1u, kind, 0u, sgn ? 1u : 0u, words); c->rxWordOff += 1; return; }
    if (own) c->rxWordOff += 1;
    g = tmp(c, "if (xn_rt_pslot(%uu, 1u, 0u, %s) != 0u) ", kind, words);
  }
  emitLane(c, "%s%s = g_rx_s(%s, %uu, %uu, %s, %s, %s);%s", g, v, va, nb, sgn ? 1u : 0u, ok, v, rxWin(c), rxTag(c));
}
// Before a kind-4 formatted fetch: 1 when rxF will make it a poison slot (rxOn without taking the site index), so the
// caller fetches with g_fetchDP (the fetch and the slot's rule in one call) and rxF uses fp_.p.
int rxFFuse(C *c, int kind, const char *b) {
  c->rxFuseOp = NULL;
  if (kind != 4 || !c->readthrough || c->pass != PASS_TEXT || c->rxCount || !rxPoison(c) || !strcmp(b, "b_")) return 0;
  const uint32_t k = c->rxSite;
  if ((c->rxKinds && !(c->rxKinds & RX_K_FMT)) || (c->rxHi && (k < c->rxLo || k >= c->rxHi))) return 0;
  if (c->rxVdstOp != c->now || c->dual || strstr(c->now->i.row->name, "d16") != NULL) return 0;
  c->rxFuseOp = c->now;
  return 1;
}
// A formatted load: kind 4 (uint4 `v`, want), 16 (d16 x4: uint2), 2 (d16 x2: uint).
void rxF(C *c, int kind, const char *f, const char *sel, const char *b, unsigned want, const char *v) {
  if (!rxOn(c, RX_K_FMT)) return;
  if (c->rxCount) { c->usesRx = 1; (void)kind, (void)f, (void)sel, (void)want, (void)v; rxCnt(c, 1, !strcmp(b, "b_") ? RXC_VFETCH : RXC_FMT, c->rxDesc); return; }
  c->usesRx = 1;
  const char *g = strcmp(b, "b_") ? rxGuard(c, "b.at", "16u") : "";
  if (rxPoison(c) && strcmp(b, "b_")) {  // a vertex-table fetch ("b_") keeps the bitmap check
    // a slot when the loaded words are the destination VGPRs as they are (kind 4 without d16 packing, d16 x4, d16 x2)
    const int own = c->rxVdstOp == c->now, packed = kind == 4 && strstr(c->now->i.row->name, "d16") != NULL;
    if (own && !c->dual && !packed) { rxPSlotF(c, f, sel, b, want, kind == 4 ? 0u : kind == 16 ? 1u : 2u, kind == 4 ? want : kind == 16 ? 2u : 1u); return; }
    g = tmp(c, "if (g_rx_fpoison(%s, %s, WINDOW) != 0u) ", f, b);
  }
  if (kind == 4) emitLane(c, "%s%s = g_rx_f(%s, %s, %s, %uu, %s, WINDOW);%s", g, v, f, sel, b, want, v, rxTag(c));
  else if (kind == 16) emitLane(c, "%s%s = g_rx_f16_4(%s, %s, %s, %s, WINDOW);%s", g, v, f, sel, b, v, rxTag(c));
  else emitLane(c, "%s%s = g_rx_f16_2(%s, %s, %s, %s, WINDOW);%s", g, v, f, sel, b, v, rxTag(c));
}
// BVH node read (check only), guarded by cond.
void rxBvh(C *c, const char *cond, const char *va, const char *span) {
  if (!rxOn(c, RX_K_BVH)) return;
  if (c->rxCount) { c->usesRx = 1; emitLane(c, "if (%s) g_rx_cnt(%uu, uint4(0u), 0u, WINDOW);", cond, (unsigned)RXC_BVH); (void)va, (void)span; return; }
  c->usesRx = 1;
  emitLane(c, "if (%s) g_rx_bvh(%s, %s, %s);%s", cond, va, span, rxWin(c), rxTag(c));
}
