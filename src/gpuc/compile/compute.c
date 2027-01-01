// Compute: the entry point, what the registers start with, and what the fixed macros of the text mean.
#include "gpuc.h"
#include "wide.h"
static unsigned product(const C *c) { return c->p->group[0] * c->p->group[1] * c->p->group[2]; }
void groupMacros(C *c, Text *t) {
  const gpuProgram *p = c->p;
  if (c->dual) {
    // 2 guest lanes per Metal thread: 1 Metal 32-thread SIMD group = 1 full 64-lane Wave64.
    // All cross-lane ops (BALLOT64, SHUFFLE, ANY) run in hardware SIMD instructions with zero TG memory, atomics, or spin-waits.
    textAdd(t, "#define LANE (h_ * 32u + simd_)\n"
      "#define INDEX (sg_ * 64u + h_ * 32u + simd_)\n"
      "#define BALLOT(m) uint(ulong(simd_ballot(m)))\n"
      "#define ANY(m) simd_any(m)\n"
      "#define LANES(v, l) simd_shuffle(v, ushort(l))\n"
      "#define BALLOT64(m) g_ballot64((m)[0], (m)[1])\n"
      "#define SHUFFLE(v, l) g_shuffle((v)[0], (v)[1], l)\n"
      "inline uint2 g_ballot64(bool m0, bool m1) { return uint2(uint(ulong(simd_ballot(m0))), uint(ulong(simd_ballot(m1)))); }\n"
      "inline uint g_shuffle(uint v0, uint v1, uint l) { uint a = simd_shuffle(v0, ushort(l & 31u)), b = simd_shuffle(v1, ushort(l & 31u)); return l < 32u ? a : b; }\n");
  } else if (c->tg64) {
    // W=1 single-lane Wave64: 2 Metal SIMD32 groups compose 1 guest Wave64.
    // Double-buffered xchg_[20] (2 x 10 uints) with phase flip xp_ uses 1 threadgroup_barrier per exchange
    // and supports fused 1..4-way v_readfirstlane (zero BALLOT64) and 1..4-way v_readlane batching.
    textAdd(t, "#define LANE lane\n"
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
      "inline uint2 g_ballot64_tg(bool m, uint sg_, uint simd_, threadgroup uint *x, thread uint &xp_) { uint b = uint(ulong(simd_ballot(m))); uint base = xp_ * 10u; xp_ ^= 1u; if (simd_ == 0u) x[base + sg_] = b; threadgroup_barrier(mem_flags::mem_threadgroup); return uint2(x[base], x[base + 1u]); }\n"
      "inline bool g_any64_tg(bool m, uint sg_, uint simd_, threadgroup uint *x, thread uint &xp_) { uint a = uint(simd_any(m)); uint base = xp_ * 10u; xp_ ^= 1u; if (simd_ == 0u) x[base + sg_] = a; threadgroup_barrier(mem_flags::mem_threadgroup); return (x[base] | x[base + 1u]) != 0u; }\n"
      "inline uint g_shuffle_tg(uint v, uint l, uint sg_, uint simd_, threadgroup uint *x, thread uint &xp_) { uint s = simd_shuffle(v, ushort(l & 31u)); uint base = xp_ * 10u; xp_ ^= 1u; if (simd_ == 0u) x[base + sg_] = s; threadgroup_barrier(mem_flags::mem_threadgroup); return x[base + ((l >> 5) & 1u)]; }\n"
      "inline uint2 g_shuffle2_tg(uint2 v, uint l, uint sg_, uint simd_, threadgroup uint *x, thread uint &xp_) { ushort li = ushort(l & 31u); uint s0 = simd_shuffle(v.x, li), s1 = simd_shuffle(v.y, li); uint base = xp_ * 10u; xp_ ^= 1u; if (simd_ == 0u) { uint o = base + sg_ * 4u; x[o] = s0; x[o + 1u] = s1; } threadgroup_barrier(mem_flags::mem_threadgroup); uint r = base + ((l >> 5) & 1u) * 4u; return uint2(x[r], x[r + 1u]); }\n"
      "inline uint3 g_shuffle3_tg(uint3 v, uint l, uint sg_, uint simd_, threadgroup uint *x, thread uint &xp_) { ushort li = ushort(l & 31u); uint s0 = simd_shuffle(v.x, li), s1 = simd_shuffle(v.y, li), s2 = simd_shuffle(v.z, li); uint base = xp_ * 10u; xp_ ^= 1u; if (simd_ == 0u) { uint o = base + sg_ * 4u; x[o] = s0; x[o + 1u] = s1; x[o + 2u] = s2; } threadgroup_barrier(mem_flags::mem_threadgroup); uint r = base + ((l >> 5) & 1u) * 4u; return uint3(x[r], x[r + 1u], x[r + 2u]); }\n"
      "inline uint4 g_shuffle4_tg(uint4 v, uint l, uint sg_, uint simd_, threadgroup uint *x, thread uint &xp_) { ushort li = ushort(l & 31u); uint s0 = simd_shuffle(v.x, li), s1 = simd_shuffle(v.y, li), s2 = simd_shuffle(v.z, li), s3 = simd_shuffle(v.w, li); uint base = xp_ * 10u; xp_ ^= 1u; if (simd_ == 0u) { uint o = base + sg_ * 4u; x[o] = s0; x[o + 1u] = s1; x[o + 2u] = s2; x[o + 3u] = s3; } threadgroup_barrier(mem_flags::mem_threadgroup); uint r = base + ((l >> 5) & 1u) * 4u; return uint4(x[r], x[r + 1u], x[r + 2u], x[r + 3u]); }\n"
      "inline uint g_rfl1_tg(uint v0, bool m, uint sg_, uint simd_, threadgroup uint *x, thread uint &xp_) { uint b = uint(ulong(simd_ballot(m))); ushort f = ushort(b ? ctz(b) : 0u); uint s0 = simd_shuffle(v0, f); uint base = xp_ * 10u; xp_ ^= 1u; if (simd_ == 0u) { x[base + sg_ * 4u] = s0; x[base + 8u + sg_] = b; } threadgroup_barrier(mem_flags::mem_threadgroup); uint o = (x[base + 8u] == 0u && x[base + 9u] != 0u) ? 4u : 0u; return x[base + o]; }\n"
      "inline uint2 g_rfl2_tg(uint2 v, bool m, uint sg_, uint simd_, threadgroup uint *x, thread uint &xp_) { uint b = uint(ulong(simd_ballot(m))); ushort f = ushort(b ? ctz(b) : 0u); uint s0 = simd_shuffle(v.x, f), s1 = simd_shuffle(v.y, f); uint base = xp_ * 10u; xp_ ^= 1u; if (simd_ == 0u) { uint o = base + sg_ * 4u; x[o] = s0; x[o + 1u] = s1; x[base + 8u + sg_] = b; } threadgroup_barrier(mem_flags::mem_threadgroup); uint r = base + ((x[base + 8u] == 0u && x[base + 9u] != 0u) ? 4u : 0u); return uint2(x[r], x[r + 1u]); }\n"
      "inline uint3 g_rfl3_tg(uint3 v, bool m, uint sg_, uint simd_, threadgroup uint *x, thread uint &xp_) { uint b = uint(ulong(simd_ballot(m))); ushort f = ushort(b ? ctz(b) : 0u); uint s0 = simd_shuffle(v.x, f), s1 = simd_shuffle(v.y, f), s2 = simd_shuffle(v.z, f); uint base = xp_ * 10u; xp_ ^= 1u; if (simd_ == 0u) { uint o = base + sg_ * 4u; x[o] = s0; x[o + 1u] = s1; x[o + 2u] = s2; x[base + 8u + sg_] = b; } threadgroup_barrier(mem_flags::mem_threadgroup); uint r = base + ((x[base + 8u] == 0u && x[base + 9u] != 0u) ? 4u : 0u); return uint3(x[r], x[r + 1u], x[r + 2u]); }\n"
      "inline uint4 g_rfl4_tg(uint4 v, bool m, uint sg_, uint simd_, threadgroup uint *x, thread uint &xp_) { uint b = uint(ulong(simd_ballot(m))); ushort f = ushort(b ? ctz(b) : 0u); uint s0 = simd_shuffle(v.x, f), s1 = simd_shuffle(v.y, f), s2 = simd_shuffle(v.z, f), s3 = simd_shuffle(v.w, f); uint base = xp_ * 10u; xp_ ^= 1u; if (simd_ == 0u) { uint o = base + sg_ * 4u; x[o] = s0; x[o + 1u] = s1; x[o + 2u] = s2; x[o + 3u] = s3; x[base + 8u + sg_] = b; } threadgroup_barrier(mem_flags::mem_threadgroup); uint r = base + ((x[base + 8u] == 0u && x[base + 9u] != 0u) ? 4u : 0u); return uint4(x[r], x[r + 1u], x[r + 2u], x[r + 3u]); }\n");
  } else {
    textAdd(t, "#define LANE lane\n#define BALLOT(m) uint(ulong(simd_ballot(m)))\n#define ANY(m) simd_any(m)\n#define LANES(v, l) simd_shuffle(v, ushort(l) & 31u)\n#define SHUFFLE(v, l) simd_shuffle(v, ushort(l) & 31u)\n");
  }
  textAdd(t, "#define FENCE atomic_thread_fence(mem_flags::mem_device | mem_flags::mem_texture, memory_order_seq_cst, thread_scope_device);\n"
    "#define FENCE_DEV atomic_thread_fence(mem_flags::mem_device, memory_order_seq_cst, thread_scope_device);\n"
    "#define FENCE_TEX atomic_thread_fence(mem_flags::mem_texture, memory_order_seq_cst, thread_scope_device);\n"
    "#define FENCE_TEX_TG atomic_thread_fence(mem_flags::mem_texture, memory_order_relaxed, thread_scope_threadgroup);\n");
  if (c->usesLds) {
    int at = c->usesLds == 2;
    textAdd(t, "#define LDS_N %uu\n#define LDS_R(a) g_ldsR(a, lds_)\n#define LDS_W(a, v) g_ldsW(a, v, lds_)\n#define LDS_R2(a) g_ldsR2(a, lds_)\n#define LDS_W2(a, v0, v1) g_ldsW2(a, uint2(v0, v1), lds_)\n#define LDS_SUB(i, m, v) g_ldsSub(i, m, v, lds_)\n", (p->lds_bytes + 3) / 4);
    textAdd(t, "inline uint g_ldsR(uint a, threadgroup %s *l) { return (a >> 2) < LDS_N ? %s : 0u; }\n", at ? "atomic_uint" : "uint", at ? "atomic_load_explicit(&l[a >> 2], memory_order_relaxed)" : "l[a >> 2]");
    textAdd(t, "inline void g_ldsW(uint a, uint v, threadgroup %s *l) { if ((a >> 2) < LDS_N) %s; }\n", at ? "atomic_uint" : "uint", at ? "atomic_store_explicit(&l[a >> 2], v, memory_order_relaxed)" : "l[a >> 2] = v");
    textAdd(t, "inline uint2 g_ldsR2(uint a, threadgroup %s *l) { uint i = a >> 2; if (__builtin_expect(i + 1u < LDS_N, 1)) return uint2(%s, %s); return uint2(g_ldsR(a, l), g_ldsR(a + 4u, l)); }\n",
            at ? "atomic_uint" : "uint",
            at ? "atomic_load_explicit(&l[i], memory_order_relaxed)" : "l[i]",
            at ? "atomic_load_explicit(&l[i + 1u], memory_order_relaxed)" : "l[i + 1u]");
    textAdd(t, "inline void g_ldsW2(uint a, uint2 v, threadgroup %s *l) { uint i = a >> 2; if (__builtin_expect(i + 1u < LDS_N, 1)) { %s; %s; } else { g_ldsW(a, v.x, l); g_ldsW(a + 4u, v.y, l); } }\n",
            at ? "atomic_uint" : "uint",
            at ? "atomic_store_explicit(&l[i], v.x, memory_order_relaxed)" : "l[i] = v.x",
            at ? "atomic_store_explicit(&l[i + 1u], v.y, memory_order_relaxed)" : "l[i + 1u] = v.y");
    if (at) textAdd(t, "inline void g_ldsSub(uint i, uint m, uint v, threadgroup atomic_uint *l) { uint old = atomic_load_explicit(&l[i], memory_order_relaxed); while (!atomic_compare_exchange_weak_explicit(&l[i], &old, (old & ~m) | v, memory_order_relaxed, memory_order_relaxed)) {} }\n");
  }
}
void groupStart(C *c, Text *t) {
  const gpuProgram *p = c->p;
  if (c->usesLds) textAdd(t, "threadgroup %s lds_[%u];\n", c->usesLds == 2 ? "atomic_uint" : "uint", p->lds_bytes > 3 ? (p->lds_bytes + 3) / 4 : 1);
  if (c->tg64 && (c->crossLane || c->anyMask)) textAdd(t, "threadgroup uint xchg_[20]; uint xp_ = 0u;\n");
  if (c->tg64 && c->waveSplit > 1u) {
    textAdd(t, "const uint sub_w_ = group_.z %% %uu, gz_ = group_.z / %uu;\n", c->waveSplit, c->waveSplit);
    textAdd(t, "const uint index_ = sub_w_ * 64u + sg_ * 32u + simd_, lane = sg_ * 32u + simd_;\n");
  } else if (!c->dual) {
    textAdd(t, "const uint index_ = sg_ * 32u + simd_, lane = index_ & %uu;\n", c->wave64 ? 63u : 31u);
  }
}
const char *barrierFlagsMask(int m) {
  switch (m) {
  case 0: return "mem_flags::mem_none";
  case 1: return "mem_flags::mem_threadgroup";
  case 2: return "mem_flags::mem_device";
  case 3: return "mem_flags::mem_device | mem_flags::mem_threadgroup";
  case 4: return "mem_flags::mem_texture";
  case 5: return "mem_flags::mem_threadgroup | mem_flags::mem_texture";
  case 6: return "mem_flags::mem_device | mem_flags::mem_texture";
  default: return "mem_flags::mem_device | mem_flags::mem_threadgroup | mem_flags::mem_texture";
  }
}
const char *barrierFlags(const C *c, int need_tg) {
  int m = (need_tg || c->usesLds || c->tg64 ? 1 : 0) | (c->r.stores_memory ? 2 : 0) | (c->r.stores_image ? 4 : 0);
  return barrierFlagsMask(m);
}
int computeNeedsRounds(const C *c) {
  if (c->p->stage != GPU_COMPUTE && c->p->stage != GPU_MESH) return 1;
  unsigned threads = product(c);
  unsigned hw_waves = c->dual ? (threads + 63u) / 64u : (threads + 31u) / 32u;
  if (hw_waves <= 1) return 0;
  if (c->hasDivBarrier && !c->dual && !c->tg64) return 1;
  // Exact CFG early-exit proof: omit barrier rounds when no branch can reach both an s_barrier and an s_endpgm without passing through a barrier.
  int nb = c->nblock;
  if (nb <= 0) return 0;
  uint8_t *has_bar = calloc((size_t)nb, 1), *has_end = calloc((size_t)nb, 1);
  uint8_t *r_bar = calloc((size_t)nb, 1), *r_end_nb = calloc((size_t)nb, 1);
  if (!has_bar || !has_end || !r_bar || !r_end_nb) { free(has_bar); free(has_end); free(r_bar); free(r_end_nb); return 1; }
  int early = 0;
  for (int b = 0; b < nb; b++) {
    const Block *bk = &c->block[b];
    for (uint32_t k = bk->first; k < bk->first + bk->count; k++) {
      const char *nm = c->op[k].i.row->name;
      if (c->op[k].i.row->enc == E_SOPP && !strcmp(nm, "s_barrier")) has_bar[b] = 1;
      if (c->op[k].i.row->enc == E_SOPP && !strcmp(nm, "s_endpgm")) has_end[b] = 1;
    }
    if (bk->next[0] < 0 && bk->next[1] < 0 && !has_end[b]) early = 1; // indirect/unknown exit
    r_bar[b] = has_bar[b];
    if (has_end[b] && !has_bar[b]) r_end_nb[b] = 1;
  }
  for (int chg = 1; chg && !early;) {
    chg = 0;
    for (int b = 0; b < nb; b++) {
      for (int s = 0; s < 2; s++) {
        int nx = c->block[b].next[s];
        if (nx < 0 || nx >= nb) continue;
        if (r_bar[nx] && !r_bar[b]) { r_bar[b] = 1; chg = 1; }
        if (!has_bar[b] && r_end_nb[nx] && !r_end_nb[b]) { r_end_nb[b] = 1; chg = 1; }
      }
    }
  }
  for (int b = 0; b < nb && !early; b++) {
    int n0 = c->block[b].next[0], n1 = c->block[b].next[1];
    if (n0 >= 0 && n1 >= 0 && n0 < nb && n1 < nb) {
      if ((r_bar[n0] && r_end_nb[n1]) || (r_bar[n1] && r_end_nb[n0])) early = 1;
    }
  }
  free(has_bar); free(has_end); free(r_bar); free(r_end_nb);
  return early;
}
void computePrologue(C *c, Text *t) {
  unsigned threads = product(c);
  if (!threads || threads > 1024) refuse(c, "host-limit: a group of %u threads", threads);
  unsigned waves = (c->tg64 && c->waveSplit > 1u) ? 2u : (c->dual ? (threads + 63u) / 64u : (threads + 31u) / 32u);
  unsigned room = waves * 32u;
  c->r.simd = 32, c->r.group[0] = room, c->r.group[1] = c->r.group[2] = 1;
  c->r.wave_split = (c->tg64 && c->waveSplit > 1u) ? c->waveSplit : 1u;
  int rounds = c->barriers && computeNeedsRounds(c);
  int borrow_lds = rounds && c->usesLds && c->p->lds_bytes > 32764u;
  textAdd(t, "#define BARRIER_FLAGS (%s)\n", barrierFlags(c, rounds));
  if (borrow_lds) {
    // Exact-32 KiB LDS compute shader with early-exit barriers: cannot add 4B live_ (would be 32772 > 32768).
    // Borrow lds_[0] between matched barriers, preserving its value bit-for-bit across every round.
    c->usesLds = 2;
    textAdd(t,
      "#define BARRIER_M(F) { threadgroup_barrier(F); "
      "uint sv_ = 0u; if (sg_ == 0u && simd_ == 0u) { sv_ = atomic_load_explicit(&lds_[0], memory_order_relaxed); atomic_store_explicit(&lds_[0], 0u, memory_order_relaxed); } "
      "threadgroup_barrier(mem_flags::mem_threadgroup); "
      "if (simd_ == 0u) atomic_store_explicit(&lds_[0], 1u, memory_order_relaxed); "
      "threadgroup_barrier(mem_flags::mem_threadgroup); "
      "threadgroup_barrier(mem_flags::mem_threadgroup); "
      "if (sg_ == 0u && simd_ == 0u) atomic_store_explicit(&lds_[0], sv_, memory_order_relaxed); "
      "threadgroup_barrier(mem_flags::mem_threadgroup); }\n"
      "#define BARRIER BARRIER_M(BARRIER_FLAGS)\n");
    textAdd(t,
      "#define END { for (;;) { "
      "threadgroup_barrier(mem_flags::mem_threadgroup); "
      "uint sv_ = 0u; if (sg_ == 0u && simd_ == 0u) { sv_ = atomic_load_explicit(&lds_[0], memory_order_relaxed); atomic_store_explicit(&lds_[0], 0u, memory_order_relaxed); } "
      "threadgroup_barrier(mem_flags::mem_threadgroup); "
      "threadgroup_barrier(mem_flags::mem_threadgroup); "
      "uint n_ = atomic_load_explicit(&lds_[0], memory_order_relaxed); "
      "threadgroup_barrier(mem_flags::mem_threadgroup); "
      "if (sg_ == 0u && simd_ == 0u) atomic_store_explicit(&lds_[0], sv_, memory_order_relaxed); "
      "threadgroup_barrier(mem_flags::mem_threadgroup); "
      "if (n_ == 0u) break; } return; }\n");
  } else if (rounds) {
    // Match mesh.c: a wave that executes s_endpgm early keeps arriving at barriers until every wave in the group has ended.
    textAdd(t, "#define BARRIER_M(F) { threadgroup_barrier(F); threadgroup_barrier(mem_flags::mem_threadgroup); }\n#define BARRIER BARRIER_M(BARRIER_FLAGS)\n");
    textAdd(t, "#define END { if (simd_ == 0u) atomic_fetch_sub_explicit(&live_, 1u, memory_order_relaxed); for (;;) { threadgroup_barrier(mem_flags::mem_threadgroup); uint n_ = atomic_load_explicit(&live_, memory_order_relaxed); threadgroup_barrier(mem_flags::mem_threadgroup); if (n_ == 0u) break; } return; }\n");
  } else {
    textAdd(t, "#define END return;\n");
  }
  groupMacros(c, t);
  if (c->tg64 && c->waveSplit > 1u) textAdd(t, "/* XN_WAVE_SPLIT=%u */\n", c->waveSplit);
  if (c->more.n) textAdd(t, "%s", c->more.p);
  if (c->p->forms & SHADER_FORM_WIDE_TEXT) gpuWideInputs(t, room, "");
  else textAdd(t, "[[kernel, max_total_threads_per_threadgroup(%u)]] void main0(constant gpuEnv &env [[buffer(0)]], uint3 group_ [[threadgroup_position_in_grid]], uint simd_ [[thread_index_in_simdgroup]], uint sg_ [[simdgroup_index_in_threadgroup]]", room);
  if (!(c->p->forms & SHADER_FORM_WIDE_TEXT)) textAdd(t, ") {\n");
  if (rounds && !borrow_lds) textAdd(t, "threadgroup atomic_uint live_;\n");
  groupStart(c, t);
  if (rounds && !borrow_lds) textAdd(t, "if (sg_ == 0u && simd_ == 0u) atomic_store_explicit(&live_, %uu, memory_order_relaxed);\nthreadgroup_barrier(mem_flags::mem_threadgroup);\n", waves);
}
// A thread's place in its group. With derivatives the console numbers threads of a plane by 2x2 squares, so four in a row are a quad.
static int squares(const C *c) { return c->quads && c->p->group[0] % 2 == 0 && c->p->group[1] % 2 == 0 && c->p->group[0] && c->p->group[1]; }
static const char *place(C *c, const char *idx, unsigned x) {
  unsigned g0 = c->p->group[0], g1 = c->p->group[1];
  if (x == 2) return tmp(c, "((%s) / %uu)", idx, g0 * g1);
  if (squares(c)) return x == 0 ? tmp(c, "(((%s) / 4u %% %uu) * 2u + ((%s) & 1u))", idx, g0 / 2, idx) : tmp(c, "(((%s) / %uu %% %uu) * 2u + ((%s) >> 1 & 1u))", idx, g0 * 2, g1 / 2, idx);
  return x == 0 ? tmp(c, "((%s) %% %uu)", idx, g0) : tmp(c, "((%s) / %uu %% %uu)", idx, g0, g1);
}
static const char *value(C *c, const gpuInit *i, unsigned x) {
  const char *idx = c->dual ? "INDEX" : "index_";
  switch (i->kind) {
  case GPU_IN_GROUP_ID:
    if ((x % 3) == 2 && c->tg64 && c->waveSplit > 1u) return tmp(c, "gz_ + env.group_base[2]");
    return tmp(c, "group_.%c + env.group_base[%u]", "xyz"[x % 3], x % 3);
  case GPU_IN_GROUP_INFO:
    if (c->tg64 && c->waveSplit > 1u)
      return tmp(c, "%uu | (sub_w_ == 0u ? 0x80000000u : 0u)", (product(c) + 63u) / 64u);
    return tmp(c, "%uu | (sg_ < %uu ? 0x80000000u : 0u)", (product(c) + (c->wave64 ? 63 : 31)) / (c->wave64 ? 64 : 32), (c->wave64 && !c->dual) ? 2u : 1u);
  case GPU_IN_LOCAL_ID: return place(c, idx, x);
  case GPU_IN_LOCAL_ID_PACKED: return tmp(c, "%s | %s << 10 | %s << 20", place(c, idx, 0), place(c, idx, 1), place(c, idx, 2));
  default: return 0;
  }
}
void computeEpilogue(C *c, Text *t) {
  registers(c, t);
  startValues(c, t, value);
  unsigned g0 = c->p->group[0] ? c->p->group[0] : 1u;
  unsigned g1 = c->p->group[1] ? c->p->group[1] : 1u;
  unsigned g2 = c->p->group[2] ? c->p->group[2] : 1u;
  unsigned prod = g0 * g1 * g2;
  if (c->dual) {
    if (g1 == 1u && g2 == 1u) {
      for (int h = 0; h < 2; h++)
        textAdd(t, "{ constexpr uint h_ = %uu; uint i_ = INDEX; m126[h_] = i_ < %uu && (env.dispatch[0] == 0u || ((group_.x + env.group_base[0]) * %uu + i_ < env.dispatch[0] && (group_.y + env.group_base[1]) < env.dispatch[1] && (group_.z + env.group_base[2]) < env.dispatch[2])); }\n",
                h, prod, g0);
    } else {
      for (int h = 0; h < 2; h++)
        textAdd(t, "{ constexpr uint h_ = %uu; uint i_ = INDEX; m126[h_] = i_ < %uu && (env.dispatch[0] == 0u || ((group_.x + env.group_base[0]) * %uu + %s < env.dispatch[0] && (group_.y + env.group_base[1]) * %uu + %s < env.dispatch[1] && (group_.z + env.group_base[2]) * %uu + %s < env.dispatch[2])); }\n",
                h, prod, g0, place(c, "i_", 0), g1, place(c, "i_", 1), g2, place(c, "i_", 2));
    }
    textAdd(t, "%s%s}\n", c->decl.p ? c->decl.p : "", c->body.p ? c->body.p : "");
  } else {
    const char *gz = (c->tg64 && c->waveSplit > 1u) ? "gz_" : "group_.z";
    if (g1 == 1u && g2 == 1u) {
      textAdd(t, "m126 = index_ < %uu && (env.dispatch[0] == 0u || ((group_.x + env.group_base[0]) * %uu + index_ < env.dispatch[0] && (group_.y + env.group_base[1]) < env.dispatch[1] && (%s + env.group_base[2]) < env.dispatch[2]));\n%s%s}\n",
              prod, g0, gz, c->decl.p ? c->decl.p : "", c->body.p ? c->body.p : "");
    } else {
      textAdd(t, "m126 = index_ < %uu && (env.dispatch[0] == 0u || ((group_.x + env.group_base[0]) * %uu + %s < env.dispatch[0] && (group_.y + env.group_base[1]) * %uu + %s < env.dispatch[1] && (%s + env.group_base[2]) * %uu + %s < env.dispatch[2]));\n%s%s}\n",
              prod, g0, place(c, "index_", 0), g1, place(c, "index_", 1), gz, g2, place(c, "index_", 2), c->decl.p ? c->decl.p : "", c->body.p ? c->body.p : "");
    }
  }
}
