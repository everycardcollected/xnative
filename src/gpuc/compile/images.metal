// Images and samplers: the row an instruction means is in the descriptor's own words (docs/ARCHITECTURE.md 4.1). This is the one place that knows them.
// A view's texture is of the instruction's dimension: 1D, 2D, 3D, cube array (a cube is one of a single cube), and their arrays.
struct ViewRow { ulong read, write; uint word1, word3, levels, generation; };
struct SamplerRow { ulong sampler, compare; uint generation, pad[3]; };
struct FaultOne { atomic_uint count; uint tag; ulong address; uint words[8]; };
__attribute__((noinline)) void g_fault(device FaultOne *f, uint4 a, uint4 b, uint tag) {
  if (atomic_fetch_add_explicit(&f->count, 1u, memory_order_relaxed)) return;
  f->tag = tag, f->address = 0ul;
  for (uint k = 0; k < 4u; k++) f->words[k] = a[k], f->words[4u + k] = b[k];
}
#define VIEWS ((device const ViewRow *)env.views)
#define SAMPLERS ((device const SamplerRow *)env.samplers)
#define VIEWS_U ((constant ViewRow *)env.views)
#define SAMPLERS_U ((constant SamplerRow *)env.samplers)
#ifdef XN_GPU_TRIPWIRES
struct TripwireRec { uint tag, row, aux0, aux1; };
struct TripwireBuf { atomic_uint count[4]; TripwireRec first[4]; };
__attribute__((noinline)) void g_tripwire(constant gpuEnv &env, uint kind, uint row, uint aux0, uint aux1) {
  if (!G_IS_FIRST) return;
  ulong p = VIEWS[0].read;
  if (!p) return;
  device TripwireBuf *tb = (device TripwireBuf *)p;
  if (atomic_fetch_add_explicit(&tb->count[kind], 1u, memory_order_relaxed) == 0u) {
    tb->first[kind].tag = env.tag;
    tb->first[kind].row = row;
    tb->first[kind].aux0 = aux0;
    tb->first[kind].aux1 = aux1;
  }
}
#define G_TW_UAV(env, r) else if (r) { g_tripwire(env, 3u, r, VIEWS[r].generation, VIEWS[r].word1); }
#else
#define G_TW_UAV(env, r)
#endif
#ifndef VIEW_ATTR
#define VIEW_ATTR __attribute__((noinline))
#endif
#define G_LK(x) __builtin_expect(bool(x), 1)
#define G_UL(x) __builtin_expect(bool(x), 0)
VIEW_ATTR uint g_view(uint4 a, uint4 b, constant gpuEnv &env, bool tell) {
  uint row = b.x & 0xffffffu;
  // Preserve real RDNA2 T# words 1..3 in a.yzw; a.x + b.z==~b.x + row generation gives 96-bit validation.
  bool ours = ((a.x ^ 0x54230001u) | (b.z ^ ~b.x)) == 0u, in_range = row != 0u && row < env.nviews;
#if defined(XN_GPU_TRIPWIRES) || defined(XN_FAULT_TRAP)
  uint row_gen = (ours && in_range) ? VIEWS[row].generation : 0u;
  if (G_LK(ours && in_range && row_gen == b.y)) {
#ifdef XN_GPU_TRIPWIRES
    if ((VIEWS[row].levels & 0x80000000u) != 0u) g_tripwire(env, 1u, row, b.y, VIEWS[row].word1);
#endif
    return row;
  }
  if (tell && !(ours && b.x == 0u && b.y == 0u) && any((a | b) != 0u)) {
#ifdef XN_GPU_TRIPWIRES
    if (ours && in_range) g_tripwire(env, 0u, row, b.y, row_gen);
    else g_tripwire(env, 2u, row, a.x, b.x);
#endif
#ifdef XN_FAULT_TRAP
    g_fault((device FaultOne *)env.fault, a, b, env.tag);
#endif
  }
#else
  (void)tell;
  if (G_LK(ours && in_range) && G_LK(VIEWS[row].generation == b.y)) return row;
#endif
  return 0u;
}
#if defined(XN_GPU_TRIPWIRES) || defined(XN_FAULT_TRAP)
VIEW_ATTR uint g_view_u(uint4 a, uint4 b, constant gpuEnv &env, bool tell) {
  a = G_UNIF(a); b = G_UNIF(b);
  return G_UNIF(g_view(a, b, env, tell));
}
#else
#ifndef XN_AI
#define XN_AI
#endif
XN_AI VIEW_ATTR uint g_view_u(uint4 a, uint4 b, constant gpuEnv &env, bool tell) {
  (void)tell;
  uint ax = G_UNIF(a.x); uint3 b3 = G_UNIF(b.xyz);
  uint row = b3.x & 0xffffffu;
  bool ours = ((ax ^ 0x54230001u) | (b3.z ^ ~b3.x)) == 0u;
  if (G_LK(ours && row != 0u && row < env.nviews) && G_LK(VIEWS_U[row].generation == b3.y)) return G_UNIF(row);
  return G_UNIF(0u);
}
#endif
inline uint g_raw_sampler(uint4 a, constant gpuEnv &env, bool is_cmp) {
  if (env.nsamplers < 512u) return 0u;
  uint w0 = a.x, w2 = a.z, w3 = a.w;
  uint cx = w0 & 7u, cy = (w0 >> 3) & 7u;
  uint ax = (cx <= 1u) ? cx : (cx == 6u ? 3u : 2u);
  uint ay = (cy <= 1u) ? cy : (cy == 6u ? 3u : 2u);
  uint cmp = (w0 >> 12) & 7u;
  uint mag = (w2 >> 20) & 3u, mn = (w2 >> 22) & 3u, mip = (w2 >> 26) & 3u;
  uint bdr = (w3 >> 30) & 3u;
  if (is_cmp && cmp != 0u) {
    uint lin = (mag & 1u) | (mn & 1u);
    uint cmode = (ax == 3u || ay == 3u) ? (bdr == 2u ? 2u : 1u) : 0u;
    return 209u + (cmp * 6u + lin * 3u + cmode);
  }
  if ((ax == 3u || ay == 3u) && (bdr == 1u || bdr == 2u)) {
    uint lin = (mag & 1u) | (mn & 1u);
    uint ml = (mip == 2u) ? 1u : 0u;
    uint an = (((mn & 2u) || (mag & 2u)) && ((w0 >> 9) & 7u) > 0u) ? 1u : 0u;
    return 257u + ((bdr - 1u) * 8u + lin * 4u + ml * 2u + an);
  }
  if (((mn & 2u) || (mag & 2u)) && ((w0 >> 9) & 7u) > 0u && mip == 2u) {
    return 193u + (ax * 4u + ay);
  }
  uint mp = mip < 3u ? mip : 2u;
  return 1u + ((((ax * 4u + ay) * 2u + (mag & 1u)) * 2u + (mn & 1u)) * 3u + mp);
}
inline float g_raw_bias(uint w2) { return __builtin_expect((w2 & 0x3fffu) == 0u, 1) ? 0.0f : float(int(w2 << 18) >> 18) * (1.0f / 256.0f); }
#ifdef XN_LEAF_INLINE
inline uint g_sampler_slow(uint4 a, constant gpuEnv &env, bool tell, bool is_cmp) {
#else
__attribute__((noinline)) static uint g_sampler_slow(uint4 a, constant gpuEnv &env, bool tell, bool is_cmp) {
#endif
  (void)tell;
  if (a.w == 0x53230001u) {
#ifdef XN_FAULT_TRAP
    if (tell) g_fault((device FaultOne *)env.fault + 1, a, uint4(0), env.tag);
#endif
    return 0u;
  }
  if (any(a != 0u)) {
    uint raw = g_raw_sampler(a, env, is_cmp);
    if (raw != 0u) return raw;
#ifdef XN_FAULT_TRAP
    if (tell) g_fault((device FaultOne *)env.fault + 1, a, uint4(0), env.tag);
#endif
  }
  return 0u;
}
VIEW_ATTR uint g_sampler(uint4 a, constant gpuEnv &env, bool tell, bool is_cmp = false) {
  bool ours = ((a.y ^ ~a.x) | ((a.x >> 24) ^ 0x5eu) | a.z) == 0u; // words 0..2 identify our sampler row even if word 3 holds other register state
  if (__builtin_expect(ours, 1)) {
    uint row = a.x & 0xffffffu;
    bool ok = row != 0u && row < env.nsamplers;
#ifdef XN_FAULT_TRAP
    if (!ok && tell) g_fault((device FaultOne *)env.fault + 1, a, uint4(0), env.tag);
#endif
    return __builtin_expect(ok, 1) ? row : 0u;
  }
  return g_sampler_slow(a, env, tell, is_cmp);
}
VIEW_ATTR uint g_sampler_u(uint4 a, constant gpuEnv &env, bool tell, bool is_cmp = false) {
  return G_UNIF(g_sampler(G_UNIF(a), env, tell, is_cmp));
}
#define READS(T, row) (*(device const T *)&VIEWS[row].read)
#define WRITES(T, row) (*(device const T *)&VIEWS[row].write)
#define ANYOF(T, row) READS(T, row)
#define SAMPLER(row) (*(device const sampler *)&SAMPLERS[row].sampler)
#define COMPARE(row) (*(device const sampler *)&SAMPLERS[row].compare)
#define READS_U(T, row) (*(constant T *)&VIEWS_U[row].read)
#define WRITES_U(T, row) (*(constant T *)&VIEWS_U[row].write)
#define ANYOF_U(T, row) READS_U(T, row)
#define SAMPLER_U(row) (*(constant sampler *)&SAMPLERS_U[row].sampler)
#define COMPARE_U(row) (*(constant sampler *)&SAMPLERS_U[row].compare)
inline uint g_layer(float z) { return uint(rint(clamp(z, 0.0f, 65535.0f))); } // NaN: 0
// a cube's face and place on it, as the guest has them (face + 8 * cube; s and t from 1 to 2), to a direction
inline float3 g_face(uint f, float u, float v, float m) {
  return f == 0u ? float3(m, -v, -u) : f == 1u ? float3(-m, -v, u) : f == 2u ? float3(u, m, v) : f == 3u ? float3(u, -m, -v) : f == 4u ? float3(u, -v, m) : float3(-u, -v, -m);
}
struct Cube { float3 dir; uint layer, face; };
inline Cube g_cube(float s, float t, float f) { uint k = g_layer(f); Cube c; c.face = k & 7u, c.layer = k >> 3; c.dir = g_face(c.face, 2.0f * (s - 1.5f), 2.0f * (t - 1.5f), 1.0f); return c; }
// point access: Apple Silicon Metal 4 returns 0 on OOB x/y/z in hardware; only mip level and array slice need explicit guard
template <typename T> inline uint4 g_read1(T t, uint x) { return as_type<uint4>(t.read(x)); }
template <typename T> inline uint4 g_read1a(T t, uint x, uint s) { return G_LK(s < t.get_array_size()) ? as_type<uint4>(t.read(x, s)) : uint4(0); }
template <typename T> inline uint4 g_read2(T t, uint2 p, uint l) { return G_LK(l < t.get_num_mip_levels()) ? as_type<uint4>(t.read(p, l)) : uint4(0); }
template <typename T> inline uint4 g_read2_0(T t, uint2 p) { return as_type<uint4>(t.read(p, 0u)); }
template <typename T> inline uint4 g_read2a(T t, uint2 p, uint s, uint l) { return G_LK(l < t.get_num_mip_levels() && s < t.get_array_size()) ? as_type<uint4>(t.read(p, s, l)) : uint4(0); }
template <typename T> inline uint4 g_read2a_0(T t, uint2 p, uint s) { return G_LK(s < t.get_array_size()) ? as_type<uint4>(t.read(p, s, 0u)) : uint4(0); }
template <typename T> inline uint4 g_read3(T t, uint3 p, uint l) { return G_LK(l < t.get_num_mip_levels()) ? as_type<uint4>(t.read(p, l)) : uint4(0); }
template <typename T> inline uint4 g_read3_0(T t, uint3 p) { return as_type<uint4>(t.read(p, 0u)); }
template <typename T> inline uint4 g_readc(T t, uint2 p, uint f, uint l) { uint sl = f / 6u; return G_LK(l < t.get_num_mip_levels() && sl < t.get_array_size()) ? as_type<uint4>(t.read(p, f % 6u, sl, l)) : uint4(0); }
template <typename T> inline uint4 g_readc_0(T t, uint2 p, uint f) { uint sl = f / 6u; return G_LK(sl < t.get_array_size()) ? as_type<uint4>(t.read(p, f % 6u, sl, 0u)) : uint4(0); }
// float-first texture load/store/gather dispatch helpers (uniform constant-space _u and device-space variants).
// Cold k != 0 (uint/int) typed-read arms are outlined noinline so hot k == 0 (float) stays inline without
// duplicating two cold view-row loads & typed reads at every call site.
#ifndef IMG_LD_ATTR
#define IMG_LD_ATTR __attribute__((noinline)) static
#endif
#define G_LD1(N, M, T, A, F) IMG_LD_ATTR uint4 N##_i(uint r, uint k, A a0, constant gpuEnv &env) { return k == 1u ? F(M(T<uint>, r), a0) : F(M(T<int>, r), a0); } inline uint4 N(uint r, uint k, A a0, constant gpuEnv &env) { if (G_UL(!r)) return uint4(0u); if (G_LK(k == 0u)) return F(M(T<float>, r), a0); return N##_i(r, k, a0, env); }
#define G_LD2(N, M, T, A, B, F) IMG_LD_ATTR uint4 N##_i(uint r, uint k, A a0, B a1, constant gpuEnv &env) { return k == 1u ? F(M(T<uint>, r), a0, a1) : F(M(T<int>, r), a0, a1); } inline uint4 N(uint r, uint k, A a0, B a1, constant gpuEnv &env) { if (G_UL(!r)) return uint4(0u); if (G_LK(k == 0u)) return F(M(T<float>, r), a0, a1); return N##_i(r, k, a0, a1, env); }
#define G_LD3(N, M, T, A, B, C, F) IMG_LD_ATTR uint4 N##_i(uint r, uint k, A a0, B a1, C a2, constant gpuEnv &env) { return k == 1u ? F(M(T<uint>, r), a0, a1, a2) : F(M(T<int>, r), a0, a1, a2); } inline uint4 N(uint r, uint k, A a0, B a1, C a2, constant gpuEnv &env) { if (G_UL(!r)) return uint4(0u); if (G_LK(k == 0u)) return F(M(T<float>, r), a0, a1, a2); return N##_i(r, k, a0, a1, a2, env); }
#define G_LP1(N, T, A, F) G_LD1(N, ANYOF, T, A, F) G_LD1(N##_u, ANYOF_U, T, A, F)
#define G_LP2(N, T, A, B, F) G_LD2(N, ANYOF, T, A, B, F) G_LD2(N##_u, ANYOF_U, T, A, B, F)
#define G_LP3(N, T, A, B, C, F) G_LD3(N, ANYOF, T, A, B, C, F) G_LD3(N##_u, ANYOF_U, T, A, B, C, F)
G_LP1(g_load1, texture1d, uint, g_read1) G_LP2(g_load1a, texture1d_array, uint, uint, g_read1a)
G_LP1(g_load2_0, texture2d, uint2, g_read2_0) G_LP2(g_load2, texture2d, uint2, uint, g_read2)
G_LP2(g_load2a_0, texture2d_array, uint2, uint, g_read2a_0) G_LP3(g_load2a, texture2d_array, uint2, uint, uint, g_read2a)
G_LP1(g_load3_0, texture3d, uint3, g_read3_0) G_LP2(g_load3, texture3d, uint3, uint, g_read3)
G_LP2(g_loadc_0, texturecube_array, uint2, uint, g_readc_0) G_LP3(g_loadc, texturecube_array, uint2, uint, uint, g_readc)
#undef G_LD1
#undef G_LD2
#undef G_LD3
#undef G_LP1
#undef G_LP2
#undef G_LP3
#define WRITES_W(T, E, row) (*(device const T<E, access::write> *)&VIEWS[row].write)
#define WRITES_W_U(T, E, row) (*(constant T<E, access::write> *)&VIEWS_U[row].write)
#define G_ST(N, M, T, A) inline void N(uint r, uint k, uint4 d, A p, constant gpuEnv &env) { if (G_LK(k == 0u)) M(T, float, r).write(as_type<float4>(d), p); else if (k == 1u) M(T, uint, r).write(d, p); else M(T, int, r).write(as_type<int4>(d), p); }
#define G_STA(N, M, T, A) inline void N(uint r, uint k, uint4 d, A p, uint s, constant gpuEnv &env) { if (G_LK(k == 0u)) { T<float, access::write> t = M(T, float, r); if (G_LK(s < t.get_array_size())) t.write(as_type<float4>(d), p, s); } else if (k == 1u) { T<uint, access::write> t = M(T, uint, r); if (G_LK(s < t.get_array_size())) t.write(d, p, s); } else { T<int, access::write> t = M(T, int, r); if (G_LK(s < t.get_array_size())) t.write(as_type<int4>(d), p, s); } }
#define G_STC(N, M) inline void N(uint r, uint k, uint4 d, uint2 p, uint f, constant gpuEnv &env) { uint fc = f % 6u, sl = f / 6u; if (G_LK(k == 0u)) { texturecube_array<float, access::write> t = M(texturecube_array, float, r); if (G_LK(sl < t.get_array_size())) t.write(as_type<float4>(d), p, fc, sl); } else if (k == 1u) { texturecube_array<uint, access::write> t = M(texturecube_array, uint, r); if (G_LK(sl < t.get_array_size())) t.write(d, p, fc, sl); } else { texturecube_array<int, access::write> t = M(texturecube_array, int, r); if (G_LK(sl < t.get_array_size())) t.write(as_type<int4>(d), p, fc, sl); } }
#define G_SP(N, T, A) G_ST(N, WRITES_W, T, A) G_ST(N##_u, WRITES_W_U, T, A)
#define G_SPA(N, T, A) G_STA(N, WRITES_W, T, A) G_STA(N##_u, WRITES_W_U, T, A)
G_SP(g_store1, texture1d, uint) G_SPA(g_store1a, texture1d_array, uint)
G_SP(g_store2, texture2d, uint2) G_SPA(g_store2a, texture2d_array, uint2)
G_SP(g_store3, texture3d, uint3) G_STC(g_storec, WRITES_W) G_STC(g_storec_u, WRITES_W_U)
#undef WRITES_W
#undef WRITES_W_U
#undef G_ST
#undef G_STA
#undef G_STC
#undef G_SP
#undef G_SPA
#define G_GATHER2D(M, r, k, s, p, o, C) (G_LK((k) == 0u) ? M(texture2d<float>, r).gather(s, p, o, C) : (k) == 1u ? as_type<float4>(M(texture2d<uint>, r).gather(s, p, o, C)) : as_type<float4>(M(texture2d<int>, r).gather(s, p, o, C)))
#define G_GATHER2DA(M, r, k, s, p, a, o, C) (G_LK((k) == 0u) ? M(texture2d_array<float>, r).gather(s, p, a, o, C) : (k) == 1u ? as_type<float4>(M(texture2d_array<uint>, r).gather(s, p, a, o, C)) : as_type<float4>(M(texture2d_array<int>, r).gather(s, p, a, o, C)))
// gather at a level: the four texels, each at its own centre
inline float4 g_gather(texture2d<float> t, sampler s, float2 p, uint l, int2 o, uint c) {
  float2 size = float2(t.get_width(l), t.get_height(l)), inv = 1.0f / size;
  float2 base = floor(p * size - 0.5f) + float2(o) + 0.5f;
  float2 u0 = base * inv, u1 = (base + 1.0f) * inv;
  float v = float(l);
  return float4(t.sample(s, float2(u0.x, u1.y), level(v))[c], t.sample(s, u1, level(v))[c], t.sample(s, float2(u1.x, u0.y), level(v))[c], t.sample(s, u0, level(v))[c]);
}
XN_AI inline uint g_vcls(uint word1) {
  uint f = (word1 >> 20) & 0x1ffu;
  uint b = 0u;
  if (__builtin_expect(f - 1u < 63u, 1)) b = uint(0x5041010008140820ul >> (f - 1u)) & 3u;
  else if (f - 69u < 8u) b = (0x92u >> (f - 69u)) & 3u;
  return (b >> 1) | ((b & 1u) << 1);
}
inline bool g_is_uint(uint word1) { return g_vcls(word1) == 1u; }
inline bool g_is_sint(uint word1) { return g_vcls(word1) == 2u; }
inline bool g_is_int(uint word1) { return g_vcls(word1) != 0u; }
inline uint g_image16(uint word1, uint v) { return __builtin_expect(g_vcls(word1) == 0u, 1) ? uint(as_type<ushort>(half(as_type<float>(v)))) : (v & 0xffffu); }
inline uint g_image16_cls(uint cls, uint v) { return __builtin_expect(cls == 0u, 1) ? uint(as_type<ushort>(half(as_type<float>(v)))) : (v & 0xffffu); }
inline uint g_image16_cls2(uint cls, uint a, uint b) { return __builtin_expect(cls == 0u, 1) ? as_type<uint>(half2(as_type<float>(a), as_type<float>(b))) : ((a & 0xffffu) | ((b & 0xffffu) << 16)); }
// R86-24b (L5): the ticket's RB-1b slot row, as MSC's dynamic stores mark it. env.tag bits 31..25 hold the ticket's
// slot + 1 (0: no slot; exec_msc_typeview.h XN_ENV_TAG_SLOT_SHIFT), view row 0's word3 / levels the slot buffer's GPU
// address (exec_metal.m; row 0 is the reserved null row, never a view), slot k at k * 32768 B (EXEC_RB_SLOT_BYTES).
inline void g_mark_slot(uint row, constant gpuEnv &env) {
  uint s1 = env.tag >> 25u;
  if (__builtin_expect(s1 != 0u && s1 <= 64u && row != 0u && row < 262144u, 0)) {
    ulong sp = ulong(VIEWS_U[0].word3) | (ulong(VIEWS_U[0].levels) << 32);
    if (sp != 0ul) {
      device atomic_uint *m = (device atomic_uint *)(sp + ulong(s1 - 1u) * 32768ul);
      uint bit = 1u << (row & 31u);
      if ((atomic_load_explicit(&m[row >> 5], memory_order_relaxed) & bit) == 0u)
        atomic_fetch_or_explicit(&m[row >> 5], bit, memory_order_relaxed);
    }
  }
}
inline void g_mark_uav(uint row, constant gpuEnv &env) {
#ifndef XN_VERTEX_STAGE
  if (simd_is_first() || row != simd_broadcast_first(row))
#endif
  {
    ulong p = VIEWS_U[0].write;
    if (__builtin_expect(p != 0ul && row < 262144u, 1)) {
      device atomic_uint *m = (device atomic_uint *)p;
      uint bit = 1u << (row & 31u);
      if (__builtin_expect((atomic_load_explicit(&m[row >> 5], memory_order_relaxed) & bit) == 0u, 0))
        atomic_fetch_or_explicit(&m[row >> 5], bit, memory_order_relaxed);
    }
    g_mark_slot(row, env);
  }
}
inline void g_mark_uav_u(uint row, constant gpuEnv &env) {
  if (G_IS_FIRST) {
    ulong p = VIEWS_U[0].write;
    if (__builtin_expect(p != 0ul && row < 262144u, 1)) {
      device atomic_uint *m = (device atomic_uint *)p;
      uint bit = 1u << (row & 31u);
      if (__builtin_expect((atomic_load_explicit(&m[row >> 5], memory_order_relaxed) & bit) == 0u, 0))
        atomic_fetch_or_explicit(&m[row >> 5], bit, memory_order_relaxed);
    }
    g_mark_slot(row, env);
  }
}
