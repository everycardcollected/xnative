// Sizes and offsets of the structs in the headers, at compile time and at run time, and what the shader translator writes for small hand-made
// shaders.
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include "gpu_abi.h"
#include "mem.h"
#include "tex.h"
#include "shader.h"
#include "exec.h"
#include "xn_ra.h"
#include "../src/gpuc/gpu.h"
#include "../../src/gpuc/backend/dxil_emit.h"

extern gpuErr gpuTranslate(const gpuProgram *, char **text, size_t *n, gpuReflect *, char why[160]);
extern gpuErr gpuTranslateOpts(const gpuProgram *, const gpuOptions *, char **text, size_t *n, gpuReflect *, char why[160]);
extern void shaderBuildGpuOptions(const ShaderCompileOpts *opts, gpuOptions *gopt);
extern int metalCompile(const char *text, size_t n, int fast_math, int preserve_inv, uint8_t **lib, size_t *bytes, char why[160]);

static int count_substr(const char *hay, const char *needle) {
  int c = 0;
  size_t nl = strlen(needle);
  for (const char *p = hay; (p = strstr(p, needle)) != NULL; p += nl) c++;
  return c;
}

static int check_fence_case(const char *name, const uint32_t *code, uint32_t words, int min_fences, int max_fences) {
  gpuInit init = {GPU_IN_USER, 0, 0, 2, 0};
  gpuProgram p = {
    .stage = GPU_COMPUTE, .code = code, .words = words,
    .flags = GPU_F_WAVE32 | GPU_F_DX10_CLAMP, .float_mode = 0xc0,
    .sgprs = 16, .vgprs = 8, .group = {32, 1, 1},
    .init = &init, .ninit = 1, .user_words = 2,
  };
  char *text = NULL; size_t len = 0; gpuReflect r = {0}; char why[160] = {0};
  if (gpuTranslate(&p, &text, &len, &r, why) != GPU_OK) {
    fprintf(stderr, "FAIL fence case %s: translate refused: %s\n", name, why);
    return 1;
  }
  // Subtract occurrences in "#define FENCE..." header macro definitions.
  int nf = count_substr(text, "FENCE") - count_substr(text, "#define FENCE");
  free(text);
  if (nf < min_fences || nf > max_fences) {
    fprintf(stderr, "FAIL fence case %s: got %d FENCEs (expected [%d..%d])\n", name, nf, min_fences, max_fences);
    return 1;
  }
  return 0;
}

static int check_fence_soundness(void) {
  // RDNA2 encodings:
  // global_load_dword v0, v[0:1], off         = 0xdc308000, 0x007d0000
  // global_load_dword v0, v[0:1], off glc     = 0xdc318000, 0x007d0000
  // global_store_dword v[0:1], v2, off        = 0xdc708000, 0x007d0200
  // global_atomic_add v0, v[0:1], v2, off glc = 0xdcc98000, 0x007d0200
  // s_waitcnt vmcnt(0)                        = 0xbf8c0070
  // s_waitcnt_vscnt null, 0                   = 0xbb7d0000
  // s_cmp_eq_u32 s0, 0                        = 0xbf008000
  // s_cbranch_scc1 +rel                       = 0xbf850000 | rel
  // s_branch +rel                             = 0xbf820000 | rel
  // s_endpgm                                  = 0xbf810000
  const uint32_t c_readonly[] = { 0xdc308000u, 0x007d0000u, 0xbf8c0070u, 0xbf810000u };
  const uint32_t c_release[]  = { 0xdc708000u, 0x007d0200u, 0xbbfd0000u, 0xdcc98000u, 0x007d0200u, 0xbf810000u };
  const uint32_t c_acquire[]  = { 0xdc318000u, 0x007d0000u, 0xbf8c0070u, 0xdc308000u, 0x007d0000u, 0xbf810000u };
  const uint32_t c_ifelse[]   = {
    0xdcc98000u, 0x007d0200u, // atomic
    0xbf008000u,              // s_cmp_eq_u32 s0, 0
    0xbf850002u,              // s_cbranch_scc1 +2 (skip 2 words -> else arm)
    0xbf8c0070u,              // then: waitcnt vmcnt(0)
    0xbf820001u,              // s_branch +1 (skip else -> end)
    0xbf8c0070u,              // else: waitcnt vmcnt(0)
    0xdc308000u, 0x007d0000u, // consumer global_load_dword after join
    0xbf810000u,              // s_endpgm
  };
  const uint32_t c_trail[]    = {
    0xdcc98000u, 0x007d0200u, // atomic (sets c->shared)
    0xdc708000u, 0x007d0200u, // ordinary store
    0xbbfd0000u,              // waitcnt_vscnt(0) before ordinary store (no release sink -> elided)
    0xdc708000u, 0x007d0200u, // ordinary store
    0xbbfd0000u,              // waitcnt_vscnt(0) before s_endpgm (command barrier drains -> elided)
    0xbf810000u,              // s_endpgm
  };
  const uint32_t c_loop[]     = {
    0xbf8c0070u,              // block 0 (loop header): waitcnt vmcnt(0)
    0xdcc98000u, 0x007d0200u, // atomic
    0xbf008000u,              // s_cmp_eq_u32 s0, 0
    0xbf85fffbu,              // s_cbranch_scc1 -5 (back to block 0)
    0xbf810000u,              // s_endpgm
  };
  if (check_fence_case("readonly_elide", c_readonly, 4, 0, 0)) return 1;
  if (check_fence_case("release_store_vscnt_atomic", c_release, 6, 1, 2)) return 1;
  if (check_fence_case("acquire_glc_vmcnt_load", c_acquire, 6, 1, 2)) return 1;
  if (check_fence_case("ifelse_both_arms_fence", c_ifelse, 10, 2, 2)) return 1;
  if (check_fence_case("trailing_stores_endpgm_elide", c_trail, 9, 0, 0)) return 1;
  if (check_fence_case("loop_header_backedge_fence", c_loop, 6, 1, 2)) return 1;
  return 0;
}

static int check_barrier_case(const char *name, const uint32_t *code, uint32_t words, uint32_t lds_bytes,
                              int exp_dev_bars, int exp_tg_only_bars) {
  gpuInit init = {GPU_IN_USER, 0, 0, 2, 0};
  gpuProgram p = {
    .stage = GPU_COMPUTE, .code = code, .words = words,
    .flags = GPU_F_WAVE32 | GPU_F_DX10_CLAMP, .float_mode = 0xc0,
    .sgprs = 16, .vgprs = 8, .group = {64, 1, 1}, .lds_bytes = lds_bytes,
    .init = &init, .ninit = 1, .user_words = 2,
  };
  char *text = NULL; size_t len = 0; gpuReflect r = {0}; char why[160] = {0};
  if (gpuTranslate(&p, &text, &len, &r, why) != GPU_OK) {
    fprintf(stderr, "FAIL barrier case %s: translate refused: %s\n", name, why);
    return 1;
  }
  const char *body = strstr(text, "void main0(");
  if (!body) { free(text); fprintf(stderr, "FAIL barrier case %s: missing main0\n", name); return 1; }
  int dev_b = count_substr(body, "threadgroup_barrier(mem_flags::mem_device") +
              count_substr(body, "BARRIER_M(mem_flags::mem_device");
  int tg_b = count_substr(body, "threadgroup_barrier(mem_flags::mem_threadgroup);") +
             count_substr(body, "BARRIER_M(mem_flags::mem_threadgroup)");
  // Subtract live_ init barrier emitted in computePrologue when rounds=1
  if (strstr(body, "atomic_store_explicit(&live_,") && tg_b > 0) tg_b--;
  free(text);
  if (dev_b != exp_dev_bars || tg_b != exp_tg_only_bars) {
    fprintf(stderr, "FAIL barrier case %s: got dev=%d tg_only=%d (expected dev=%d tg_only=%d)\n",
            name, dev_b, tg_b, exp_dev_bars, exp_tg_only_bars);
    return 1;
  }
  return 0;
}

static int check_barrier_and_alu_soundness(void) {
  // s_barrier                                    = 0xbf8a0000
  // ds_write_b32 v0, v1                          = 0xd8340000, 0x00000100
  // ds_read_b32 v2, v0                           = 0xd8d80000, 0x02000000
  // global_load_dword v0, v[0:1], off            = 0xdc308000, 0x007d0000
  // global_store_dword v[0:1], v2, off           = 0xdc708000, 0x007d0200
  // global_atomic_add v0, v[0:1], v2, off glc    = 0xdcc98000, 0x007d0200
  // 1. Positive elision: 2 LDS-only barriers followed by trailing global_store -> 0 dev, 2 tg_only
  const uint32_t b_trail_store[] = {
    0xd8340000u, 0x00000100u, // ds_write_b32
    0xbf8a0000u,              // s_barrier #1 (no prior global -> tg_only)
    0xd8d80000u, 0x02000000u, // ds_read_b32
    0xbf8a0000u,              // s_barrier #2 (no prior global -> tg_only)
    0xdc708000u, 0x007d0200u, // trailing global_store_dword
    0xbf810000u,              // s_endpgm
  };
  // 2. Mixed: global_load -> barrier #1 (WAR -> keep dev) -> LDS -> barrier #2 (no dev since #1 -> tg_only) -> global_store
  const uint32_t b_war_then_lds[] = {
    0xdc308000u, 0x007d0000u, // global_load_dword
    0xd8340000u, 0x00000100u, // ds_write_b32
    0xbf8a0000u,              // s_barrier #1 (WAR with trailing store -> keep mem_device)
    0xd8d80000u, 0x02000000u, // ds_read_b32
    0xbf8a0000u,              // s_barrier #2 (killed by #1 -> downgrade to mem_threadgroup)
    0xdc708000u, 0x007d0200u, // global_store_dword
    0xbf810000u,              // s_endpgm
  };
  // 3. Negative (must keep mem_device): RAW global_store -> s_barrier -> global_load
  const uint32_t b_raw[] = {
    0xdc708000u, 0x007d0200u, // global_store_dword
    0xbf8a0000u,              // s_barrier (RAW -> keep mem_device)
    0xdc308000u, 0x007d0000u, // global_load_dword
    0xbf810000u,              // s_endpgm
  };
  // 4. Negative (must keep mem_device): WAW global_store -> s_barrier -> global_store
  const uint32_t b_waw[] = {
    0xdc708000u, 0x007d0200u, // global_store_dword
    0xbf8a0000u,              // s_barrier (WAW -> keep mem_device)
    0xdc708000u, 0x007d0200u, // global_store_dword
    0xbf810000u,              // s_endpgm
  };
  // 5. Negative (must keep mem_device): loop with s_barrier at top and global_store in body
  const uint32_t b_loop[] = {
    0xbf8a0000u,              // loop header: s_barrier (backedge brings store -> keep mem_device)
    0xdc708000u, 0x007d0200u, // global_store_dword
    0xbf008000u,              // s_cmp_eq_u32 s0, 0
    0xbf85fffbu,              // s_cbranch_scc1 -5 (back to loop header)
    0xbf810000u,              // s_endpgm
  };
  // 6. Positive elision: LDS barrier before trailing global_atomic (sets c->shared=1) -> 0 dev, 1 tg_only
  const uint32_t b_trail_atomic[] = {
    0xd8340000u, 0x00000100u, // ds_write_b32
    0xbf8a0000u,              // s_barrier (no prior global -> tg_only even with c->shared=1)
    0xd8d80000u, 0x02000000u, // ds_read_b32
    0xdcc98000u, 0x007d0200u, // global_atomic_add
    0xbf810000u,              // s_endpgm
  };
  if (check_barrier_case("lds_trailing_store", b_trail_store, 9, 256, 0, 2)) return 1;
  if (check_barrier_case("war_then_lds_only", b_war_then_lds, 11, 256, 1, 1)) return 1;
  if (check_barrier_case("raw_keep_dev", b_raw, 6, 256, 1, 0)) return 1;
  if (check_barrier_case("waw_keep_dev", b_waw, 6, 256, 1, 0)) return 1;
  if (check_barrier_case("loop_store_keep_dev", b_loop, 6, 256, 1, 0)) return 1;
  if (check_barrier_case("lds_trailing_atomic", b_trail_atomic, 8, 256, 0, 1)) return 1;

  // 7. Verify LDS_R2/LDS_W2 vectorization, native half2, extract_bits, median3, and single-shuffle quad_shuffle_xor
  const uint32_t c_alu_lds[] = {
    0xd8380100u, 0x00020100u, // ds_write2_b32 v0, v1, v2 offset0:0 offset1:1 -> LDS_W2
    0xd8dc0100u, 0x02000000u, // ds_read2_b32 v[2:3], v0 offset0:0 offset1:1  -> LDS_R2
    0xd8d480b1u, 0x01000000u, // ds_swizzle_b32 v1, v0 offset:0x80b1          -> quad_shuffle_xor
    0xcc0e4003u, 0x1c0a0300u, // v_pk_fma_f16 v3, v0, v1, v2                  -> fma(as_type<half2>(...)...)
    0xd5480003u, 0x021d0b00u, // v_bfe_u32 v3, v0, 5, 7                       -> extract_bits(..., 5u, 7u)
    0xd5580003u, 0x040a0300u, // v_med3_i32 v3, v0, v1, v2                    -> median3(...)
    0xbf810000u,              // s_endpgm
  };
  gpuInit init = {GPU_IN_USER, 0, 0, 2, 0};
  gpuProgram p = {
    .stage = GPU_COMPUTE, .code = c_alu_lds, .words = 13,
    .flags = GPU_F_WAVE32 | GPU_F_DX10_CLAMP, .float_mode = 0xc0,
    .sgprs = 16, .vgprs = 8, .group = {64, 1, 1}, .lds_bytes = 256,
    .init = &init, .ninit = 1, .user_words = 2,
  };
  char *text = NULL; size_t len = 0; gpuReflect r = {0}; char why[160] = {0};
  if (gpuTranslate(&p, &text, &len, &r, why) != GPU_OK) {
    fprintf(stderr, "FAIL alu_lds case: translate refused: %s\n", why);
    return 1;
  }
  const char *body = strstr(text, "void main0(");
  int ok = body &&
           strstr(body, "LDS_W2(") &&
           strstr(body, "LDS_R2(") &&
           strstr(body, "quad_shuffle_xor(select(0u,") &&
           strstr(body, "as_type<half2>(") &&
           strstr(body, "extract_bits(") &&
           strstr(body, "median3(");
  if (!ok) {
    fprintf(stderr, "FAIL alu_lds case: missing expected vectorized LDS / native ALU lowering\n");
    free(text);
    return 1;
  }
  free(text);
  return 0;
}

static int check_tex_fmt_pixel_vertex(void) {
  // 1. Exhaustive 512-entry parity check for g_vcls optimization (images.metal).
  for (uint32_t f = 0; f < 512u; f++) {
    int orig_u = f < 64u ? (int)((0x5041010008140820ull >> f) & 1ull) : f < 128u ? (int)((0x920ull >> (f - 64u)) & 1ull) : 0;
    int orig_s = f < 64u ? (int)((0xa082020010281040ull >> f) & 1ull) : f < 128u ? (int)((0x1240ull >> (f - 64u)) & 1ull) : 0;
    uint32_t orig_cls = orig_u ? 1u : orig_s ? 2u : 0u;
    uint32_t b = 0u;
    if (f - 1u < 63u) b = (uint32_t)(0x5041010008140820ull >> (f - 1u)) & 3u;
    else if (f - 69u < 8u) b = (0x92u >> (f - 69u)) & 3u;
    uint32_t new_cls = (b >> 1) | ((b & 1u) << 1);
    if (new_cls != orig_cls) {
      fprintf(stderr, "FAIL g_vcls mismatch at f=%u: got %u expected %u\n", f, new_cls, orig_cls);
      return 1;
    }
  }
  // 2. Exhaustive 128-entry parity check for g_fmt_cls optimization (formats.metal).
  for (uint32_t f = 0; f < 128u; f++) {
    uint32_t num =
      (f == 0u || f > 77u || (f >= 30u && f < 36u) || (f >= 37u && f < 43u) || f == 46u || f == 47u) ? 0u :
      f < 7u ? f - 1u : f < 14u ? f - 7u : f < 20u ? f - 14u : f < 23u ? f - 16u : f < 30u ? f - 23u :
      f < 37u ? f - 30u : f < 44u ? f - 37u : f < 50u ? f - 44u : f < 56u ? f - 50u : f < 62u ? f - 56u :
      f < 65u ? f - 58u : f < 72u ? f - 65u : f < 75u ? f - 68u : f - 71u;
    uint32_t orig_cls = (num == 4u) ? 1u : (num == 5u) ? 2u : 0u;
    uint32_t b = 0u;
    if (f - 1u < 63u) b = (uint32_t)(0x5041000008140820ull >> (f - 1u)) & 3u;
    else if (f - 69u < 8u) b = (0x92u >> (f - 69u)) & 3u;
    uint32_t new_cls = (b >> 1) | ((b & 1u) << 1);
    if (new_cls != orig_cls) {
      fprintf(stderr, "FAIL g_fmt_cls mismatch at f=%u: got %u expected %u (num=%u)\n", f, new_cls, orig_cls, num);
      return 1;
    }
  }
  // 3. MIMG & formatted-buffer codegen checks (asserting on emitted main0 body, not header library text):
  //   image_load (op=0, dim=1, unorm=1) dmask=0x1/0x2/0x4/0x8 -> single-channel direct assignment (.x/.y/.z/.w)
  //   image_sample_lz (op=39, dim=1, ssamp=s[4:7]) dmask=0x2/0x4/0x8 -> single-channel direct assignment
  //   image_gather4_lz (op=71, dim=5=2d_array, dmask=1, ssamp=s[4:7]) -> G_GATHER2DA(..., float2(...), g_layer(...), ...)
  //   image_store (op=8, dim=1, dmask=0xf, unorm=1) -> g_store2_u(
  //   image_sample_d (op=0x22, dim=1, dmask=0xf) -> G_UL(sN & 0x3fffu) guard + single exp2(g_raw_bias(
  //   tbuffer_load_format_xy (fmt=24) -> g_fetchD(24u, 0xfacu,
  //   buffer_load_format_d16_xyzw (op=131) / buffer_store_format_d16_xyzw (op=135) -> g_fetchD16_4 / g_putD16_4
  const uint32_t c_tex[] = {
    0xf0001108u, 0x00000000u, // image_load v0, dim=2d, dmask=0x1
    0xf0001208u, 0x00000100u, // image_load v1, dim=2d, dmask=0x2
    0xf0001408u, 0x00000200u, // image_load v2, dim=2d, dmask=0x4
    0xf0001808u, 0x00000300u, // image_load v3, dim=2d, dmask=0x8
    0xf09c0208u, 0x00200400u, // image_sample_lz v4, dim=2d, dmask=0x2
    0xf09c0408u, 0x00200500u, // image_sample_lz v5, dim=2d, dmask=0x4
    0xf09c0808u, 0x00200600u, // image_sample_lz v6, dim=2d, dmask=0x8
    0xf11c0128u, 0x00200800u, // image_gather4_lz v[8:11], dim=2d_array, dmask=0x1
    0xf0201f08u, 0x00000000u, // image_store dim=2d, dmask=0xf
    0xf0880f08u, 0x00200000u, // image_sample_d dim=2d, dmask=0xf
    0xe8c10000u, 0x80000000u, // tbuffer_load_format_xy fmt=24
    0xe20c0000u, 0x80000000u, // buffer_load_format_d16_xyzw
    0xe21c0000u, 0x80000000u, // buffer_store_format_d16_xyzw
    0xbf810000u,
  };
  gpuInit init_t = {GPU_IN_USER, 0, 0, 8, 0};
  gpuProgram pt = {
    .stage = GPU_COMPUTE, .code = c_tex, .words = (uint32_t)(sizeof(c_tex) / 4u),
    .flags = GPU_F_WAVE32 | GPU_F_DX10_CLAMP, .float_mode = 0xc0,
    .sgprs = 16, .vgprs = 16, .group = {32, 1, 1},
    .init = &init_t, .ninit = 1, .user_words = 8,
  };
  char *text = NULL; size_t len = 0; gpuReflect r = {0}; char why[160] = {0};
  if (gpuTranslate(&pt, &text, &len, &r, why) != GPU_OK) {
    fprintf(stderr, "FAIL tex_fmt case: translate refused: %s\n", why);
    return 1;
  }
  const char *body = strstr(text, "void main0(");
  const char *st = strstr(text, "#define WRITES_W(");
  const char *mu = strstr(text, "inline void g_mark_uav(");
  int ok = body && st && st < body && mu && mu < body &&
           strstr(st, "access::write") && strstr(st, "access::write") < body &&
           !strstr(text, "#define WRITES_RW(") &&
           strstr(mu, "atomic_load_explicit") && strstr(mu, "atomic_load_explicit") < body &&
           strstr(body, "v0 = g_load2_0_u(") && strstr(body, ", env).x;") &&
           strstr(body, "v1 = g_load2_0_u(") && strstr(body, ", env).y;") &&
           strstr(body, "v2 = g_load2_0_u(") && strstr(body, ", env).z;") &&
           strstr(body, "v3 = g_load2_0_u(") && strstr(body, ", env).w;") &&
           strstr(body, "v4 = G_LK(") && strstr(body, ".y) : 0u;") &&
           strstr(body, "v5 = G_LK(") && strstr(body, ".z) : 0u;") &&
           strstr(body, "v6 = G_LK(") && strstr(body, ".w) : 0u;") &&
           strstr(body, "G_GATHER2DA(READS_U,") && strstr(body, "), g_layer(") &&
           strstr(body, "g_store2_u(") &&
           strstr(body, "if (G_UL(s6 & 0x3fffu))") &&
           count_substr(body, "exp2(g_raw_bias(") == 1 &&
           strstr(body, "g_fetchD(24u, 0xfacu,") &&
           strstr(body, "g_fetchD16_4(") &&
           strstr(body, "g_putD16_4(");
  free(text);
  if (!ok) {
    fprintf(stderr, "FAIL tex_fmt case: missing expected fast texture/format codegen in shader body\n");
    return 1;
  }
  // 4. Vertex vfetch codegen check (asserting inside static Raw g_run body, including vbt==0 else branch):
  //    s_swappc_b64 s[4:5], s[0:1] = 0xbe842100; exp pos0 v0,v1,v2,v3 done = 0xf80008cf, 0x03020100
  const uint32_t c_vs[] = { 0xbe842100u, 0xf80008cfu, 0x03020100u, 0xbf810000u };
  gpuInit init_v = {GPU_IN_USER, 0, 0, 2, 0};
  gpuProgram pv = {
    .stage = GPU_VERTEX, .code = c_vs, .words = 4,
    .flags = GPU_F_WAVE32 | GPU_F_DX10_CLAMP, .float_mode = 0xc0,
    .sgprs = 8, .vgprs = 8, .init = &init_v, .ninit = 1, .user_words = 2,
    .vfetch = {{0, 0xf, 0, 0}, {1, 0x3, 4, 0}}, .nvfetch = 2,
  };
  if (gpuTranslate(&pv, &text, &len, &r, why) != GPU_OK) {
    fprintf(stderr, "FAIL vs_vfetch case: translate refused: %s\n", why);
    return 1;
  }
  const char *vs_body = strstr(text, "static Raw g_run(");
  const char *vs_else = vs_body ? strstr(vs_body, "} else {") : NULL;
  int vs_ok = vs_body &&
              strstr(vs_body, "g_winbase(vbt") &&
              strstr(vs_body, "g_sload4_h(vwb") &&
              vs_else && strstr(vs_else, "v0 = 0u;") && strstr(vs_else, "v5 = 0u;") &&
              strstr(vs_body, "o_.pos = as_type<float4>(uint4(");
  free(text);
  if (!vs_ok) {
    fprintf(stderr, "FAIL vs_vfetch case: missing expected WinBase vfetch / else-zero / vector pos export in body\n");
    return 1;
  }
  // 5. Pixel MRT vector export check (asserting inside main0 body): exp mrt0 v0,v1,v2,v3 done vm = 0xf800180f, 0x03020100
  const uint32_t c_ps[] = { 0xf800180fu, 0x03020100u, 0xbf810000u };
  gpuProgram pp = {
    .stage = GPU_PIXEL, .code = c_ps, .words = 3,
    .flags = GPU_F_WAVE32 | GPU_F_DX10_CLAMP, .float_mode = 0xc0,
    .sgprs = 8, .vgprs = 8, .export_format = {9},
  };
  if (gpuTranslate(&pp, &text, &len, &r, why) != GPU_OK) {
    fprintf(stderr, "FAIL ps_export case: translate refused: %s\n", why);
    return 1;
  }
  const char *ps_body = strstr(text, "Out main0(");
  int ps_ok = ps_body && strstr(ps_body, "o0_ = as_type<float4>(uint4(") && !strstr(ps_body, "float depth_ = 0.0f;");
  free(text);
  if (!ps_ok) {
    fprintf(stderr, "FAIL ps_export case: missing expected vector MRT export or unused depth_ elision in body\n");
    return 1;
  }
  return 0;
}

static int translate_w64(const char *name, gpuStage stage, const uint32_t *code, uint32_t words,
                         uint32_t g0, uint32_t lds_bytes, uint32_t vgprs, char **out_text) {
  gpuInit inits[2] = {
    {GPU_IN_USER, 0, (uint8_t)(stage == GPU_MESH ? 8 : 0), 2, 0},
    {GPU_IN_LOCAL_ID, 1, 0, 1, 0},
  };
  gpuProgram p = {
    .stage = stage, .code = code, .words = words,
    .flags = GPU_F_DX10_CLAMP, .float_mode = 0xc0, // Wave64 (no GPU_F_WAVE32)
    .sgprs = 16, .vgprs = vgprs, .group = {g0, 1, 1}, .lds_bytes = lds_bytes,
    .init = inits, .ninit = stage == GPU_MESH ? 1 : 2, .user_words = 2,
    .mesh_vertices = stage == GPU_MESH ? 64 : 0,
    .mesh_primitives = stage == GPU_MESH ? 64 : 0,
  };
  size_t len = 0; gpuReflect r = {0}; char why[160] = {0};
  if (gpuTranslate(&p, out_text, &len, &r, why) != GPU_OK) {
    fprintf(stderr, "FAIL w64 case %s: translate refused: %s\n", name, why);
    return 1;
  }
  return 0;
}

static int check_mode(const char *name, gpuStage stage, const uint32_t *code, uint32_t words,
                          uint32_t g0, uint32_t lds_bytes, int exp_mode /* 0=W1, 1=tg64, 2=dual, -1=not-W1 */) {
  char *text = NULL;
  if (translate_w64(name, stage, code, words, g0, lds_bytes, 8, &text) != 0) return 1;
  int is_tg64 = strstr(text, "g_any64_tg") != NULL;
  int is_dual = strstr(text, "constexpr uint h_ = 0u;") != NULL;
  int got = is_tg64 ? 1 : is_dual ? 2 : 0;
  free(text);
  if ((exp_mode == -1 && got == 0) || (exp_mode >= 0 && got != exp_mode)) {
    fprintf(stderr, "FAIL w64 case %s: got mode=%d (0=W1,1=tg64,2=dual), expected %d\n", name, got, exp_mode);
    return 1;
  }
  return 0;
}

static int check_wave64_soundness(void) {
  #define W64_SOP1(op, dst, s0)     ((0x17du << 23) | ((uint32_t)(dst) << 16) | ((uint32_t)(op) << 8) | (uint32_t)(s0))
  #define W64_SOP2(op, dst, s0, s1) ((2u << 30) | ((uint32_t)(op) << 23) | ((uint32_t)(dst) << 16) | ((uint32_t)(s1) << 8) | (uint32_t)(s0))
  #define W64_SOPC(op, s0, s1)      ((0x17eu << 23) | ((uint32_t)(op) << 16) | ((uint32_t)(s1) << 8) | (uint32_t)(s0))
  #define W64_SOPP(op, simm)        ((0x17fu << 23) | ((uint32_t)(op) << 16) | ((uint32_t)(simm) & 0xffffu))
  #define W64_VOP1(op, dst, s0)     ((0x3fu << 25) | ((uint32_t)(dst) << 17) | ((uint32_t)(op) << 9) | (uint32_t)(s0))
  #define W64_VOP2(op, dst, s0, v1) (((uint32_t)(op) << 25) | ((uint32_t)(dst) << 17) | ((uint32_t)(v1) << 9) | (uint32_t)(s0))
  #define W64_VOPC(op, s0, v1)      ((0x3eu << 25) | ((uint32_t)(op) << 17) | ((uint32_t)(v1) << 9) | (uint32_t)(s0))
  #define W64_VOP3_0(op, dst)       ((0x35u << 26) | ((uint32_t)(op) << 16) | (uint32_t)(dst))
  #define W64_VOP3_1(s0, s1, s2)    ((uint32_t)(s0) | ((uint32_t)(s1) << 9) | ((uint32_t)(s2) << 18))

  // 1a. Positive: non-entry block ds_write -> s_barrier -> ds_read promotes to W=1.
  const uint32_t w_lds_bar[] = {
    W64_SOPC(0, 0, 128),        // s_cmp_eq_u32 s0, 0
    W64_SOPP(5, 0),             // s_cbranch_scc1 +0 (creates non-entry block)
    0xd8340000u, 0x00000100u,   // ds_write_b32 v0, v1
    W64_SOPP(10, 0),            // s_barrier
    0xd8d80000u, 0x02000000u,   // ds_read_b32 v2, v0
    W64_SOPP(1, 0),             // s_endpgm
  };
  // 1b. Negative (lds_order soundness): ds_write -> ds_read without s_barrier must stay dual/tg64.
  const uint32_t w_lds_nobar[] = {
    0xd8340000u, 0x00000100u,   // ds_write_b32 v0, v1
    0xd8d80000u, 0x02000000u,   // ds_read_b32 v2, v0 (no s_barrier -> Wave64 lockstep LDS)
    W64_SOPP(1, 0),             // s_endpgm
  };
  if (check_mode("lds_nonentry_with_barrier_w1", GPU_COMPUTE, w_lds_bar, 8, 64, 256, 0)) return 1;
  if (check_mode("lds_no_barrier_not_w1", GPU_COMPUTE, w_lds_nobar, 5, 64, 256, -1)) return 1;

  // 2a. Positive (divHiBit): 64-thread CS, v0 < 64 => (v0 >> 6) is wave-uniform => v_readfirstlane promotes to W=1.
  const uint32_t w_divhi_ok[] = {
    W64_VOP2(22, 1, 128 + 6, 0), // v_lshrrev_b32 v1, 6, v0
    W64_VOP1(2, 2, 256 + 1),     // v_readfirstlane_b32 s2, v1
    W64_SOPC(0, 2, 128),         // s_cmp_eq_u32 s2, 0
    W64_SOPP(5, 1),              // s_cbranch_scc1 +1
    W64_VOP1(1, 3, 128 + 1),     // v_mov_b32 v3, 1
    W64_SOPP(1, 0),              // s_endpgm
  };
  // 2b. Negative (divHiBit): (v0 >> 5) differs across lower/upper SIMD32 halves => must not promote to W=1.
  const uint32_t w_divhi_bad[] = {
    W64_VOP2(22, 1, 128 + 5, 0), // v_lshrrev_b32 v1, 5, v0
    W64_VOP1(2, 2, 256 + 1),     // v_readfirstlane_b32 s2, v1
    W64_SOPC(0, 2, 128),         // s_cmp_eq_u32 s2, 0
    W64_SOPP(5, 1),              // s_cbranch_scc1 +1
    W64_VOP1(1, 3, 128 + 1),     // v_mov_b32 v3, 1
    W64_SOPP(1, 0),              // s_endpgm
  };
  if (check_mode("divhibit_shr6_w1", GPU_COMPUTE, w_divhi_ok, 6, 64, 0, 0)) return 1;
  if (check_mode("divhibit_shr5_not_w1", GPU_COMPUTE, w_divhi_bad, 6, 64, 0, -1)) return 1;

  // 3a. Positive (rflActUnifSafe): ACT_UNIF v_readfirstlane feeding only guarded VALU (dead before exec restore) => W=1.
  const uint32_t w_rfl_safe[] = {
    W64_VOPC(193, 128 + 16, 0),  // v_cmp_lt_u32 vcc, 16, v0 (divergent across halves)
    W64_SOP1(36, 4, 106),        // s_and_saveexec_b64 s[4:5], vcc
    W64_VOP1(1, 2, 0),           // v_mov_b32 v2, s0 (ACT_UNIF: cv[v2]==1)
    W64_VOP1(2, 6, 256 + 2),     // v_readfirstlane_b32 s6, v2
    W64_VOP2(37, 3, 6, 0),       // v_add_nc_u32 v3, s6, v0 (only guarded VALU, s6 dead after)
    W64_SOP1(4, 126, 4),         // s_mov_b64 exec, s[4:5]
    W64_SOPP(1, 0),              // s_endpgm
  };
  // 3b. Negative: ACT_UNIF v_readfirstlane feeding scalar branch => must not promote to W=1.
  const uint32_t w_rfl_unsafe[] = {
    W64_VOPC(193, 128 + 16, 0),  // v_cmp_lt_u32 vcc, 16, v0
    W64_SOP1(36, 4, 106),        // s_and_saveexec_b64 s[4:5], vcc
    W64_VOP1(1, 2, 0),           // v_mov_b32 v2, s0 (ACT_UNIF: cv[v2]==1)
    W64_VOP1(2, 6, 256 + 2),     // v_readfirstlane_b32 s6, v2
    W64_SOPC(0, 6, 128),         // s_cmp_eq_u32 s6, 0 (observable in empty half)
    W64_SOPP(5, 1),              // s_cbranch_scc1 +1
    W64_VOP1(1, 3, 128 + 1),     // v_mov_b32 v3, 1
    W64_SOP1(4, 126, 4),         // s_mov_b64 exec, s[4:5]
    W64_SOPP(1, 0),              // s_endpgm
  };
  // 3c. Positive (fullS exec-restore): MS shader makes v0 divergent via v_mbcnt_lo(-1,0),
  // restores exec from saved fullS (-1) => subsequent v2 is ALL_UNIF => W=1.
  const uint32_t w_fulls_ms[] = {
    W64_SOP1(4, 126, 193),              // s_mov_b64 exec, -1
    W64_VOP3_0(869, 0), W64_VOP3_1(193, 128, 0), // v_mbcnt_lo_u32_b32 v0, -1, 0 (the lane's number, different in each)
    W64_VOPC(193, 128 + 16, 0),         // v_cmp_lt_u32 vcc, 16, v0
    W64_SOP1(36, 4, 106),               // s_and_saveexec_b64 s[4:5], vcc (s[4:5] is fullS)
    W64_SOP1(4, 126, 4),                // s_mov_b64 exec, s[4:5] (restores *execDiv=0 & fullS)
    W64_VOP1(1, 2, 8),                  // v_mov_b32 v2, s8 (ALL_UNIF: cv[v2]==0)
    W64_VOP1(2, 6, 256 + 2),            // v_readfirstlane_b32 s6, v2
    W64_SOPC(0, 6, 128),                // s_cmp_eq_u32 s6, 0
    W64_SOPP(5, 1),                     // s_cbranch_scc1 +1
    W64_VOP1(1, 3, 128 + 1),            // v_mov_b32 v3, 1
    W64_SOPP(1, 0),                     // s_endpgm
  };
  if (check_mode("rfl_act_unif_guarded_valu_w1", GPU_COMPUTE, w_rfl_safe, 7, 64, 0, 0)) return 1;
  if (check_mode("rfl_act_unif_branch_not_w1", GPU_COMPUTE, w_rfl_unsafe, 9, 64, 0, -1)) return 1;
  if (check_mode("ms_fulls_exec_restore_w1", GPU_MESH, w_fulls_ms, 12, 64, 0, 0)) return 1;

  // 4a. Positive (tg64 fused RFL2 + localVccBranch == 1):
  // High VGPR pressure (>=56 used VGPRs) triggers tg64; two consecutive divergent v_readfirstlane_b32
  // emit RFL2 (0 BALLOT64), and uniform vcc under non-empty exec elides ANY(m106).
  uint32_t w_tg64_opt[72];
  uint32_t n_opt = 0;
  for (uint32_t vr = 1; vr <= 56; vr++) w_tg64_opt[n_opt++] = W64_VOP1(1, vr, 128 + 1); // v_mov_b32 v[vr], 1
  w_tg64_opt[n_opt++] = W64_VOP1(2, 2, 256 + 0);     // v_readfirstlane_b32 s2, v0 (divergent -> forces tg64)
  w_tg64_opt[n_opt++] = W64_VOP1(2, 3, 256 + 1);     // v_readfirstlane_b32 s3, v1 (batched -> RFL2)
  w_tg64_opt[n_opt++] = W64_SOPP(8, 5);              // s_cbranch_execz +5 (after fallthrough, exec is non-empty)
  w_tg64_opt[n_opt++] = W64_SOPC(0, 2, 3);           // s_cmp_eq_u32 s2, s3
  w_tg64_opt[n_opt++] = W64_SOP2(11, 106, 193, 128); // s_cselect_b64 vcc, -1, 0 (uniform mask)
  w_tg64_opt[n_opt++] = W64_SOP2(15, 106, 126, 106); // s_and_b64 vcc, exec, vcc (subExec uniform mask)
  w_tg64_opt[n_opt++] = W64_SOPP(6, 1);              // s_cbranch_vccz +1 -> localVccBranch==1 -> !u106 (0 ANY(m106))
  w_tg64_opt[n_opt++] = W64_VOP1(1, 4, 128 + 2);     // v_mov_b32 v4, 2
  w_tg64_opt[n_opt++] = W64_SOPP(1, 0);              // s_endpgm
  char *text = NULL;
  if (translate_w64("tg64_rfl2_localvcc", GPU_COMPUTE, w_tg64_opt, n_opt, 64, 0, 64, &text) != 0) return 1;
  const char *body = strstr(text, "void main0(");
  int ok_tg = body &&
              strstr(text, "g_any64_tg") &&
              strstr(body, "RFL2(") &&
              !strstr(body, "BALLOT64(") &&
              !strstr(body, "ANY(m106)") &&
              strstr(body, "u106");
  if (!ok_tg) {
    fprintf(stderr, "FAIL w64 case tg64_rfl2_localvcc: expected tg64 with RFL2, 0 BALLOT64, 0 ANY(m106), u106\n");
    free(text);
    return 1;
  }
  free(text);

  // 4b. Negative (tg64 divergent vcc must keep ANY(m106) and emit 0 dead u106):
  uint32_t w_tg64_divvcc[72];
  uint32_t n_neg = 0;
  for (uint32_t vr = 1; vr <= 56; vr++) w_tg64_divvcc[n_neg++] = W64_VOP1(1, vr, 128 + 1);
  w_tg64_divvcc[n_neg++] = W64_VOP1(2, 2, 256 + 0);     // v_readfirstlane_b32 s2, v0 (forces tg64)
  w_tg64_divvcc[n_neg++] = W64_VOPC(193, 128 + 16, 0);  // v_cmp_lt_u32 vcc, 16, v0 (divergent vcc)
  w_tg64_divvcc[n_neg++] = W64_SOPP(6, 1);              // s_cbranch_vccz +1 (must emit ANY(m106).)
  w_tg64_divvcc[n_neg++] = W64_VOP1(1, 4, 2);           // v_mov_b32 v4, s2
  w_tg64_divvcc[n_neg++] = W64_SOPP(1, 0);              // s_endpgm
  text = NULL;
  if (translate_w64("tg64_divvcc_keeps_any", GPU_COMPUTE, w_tg64_divvcc, n_neg, 64, 0, 64, &text) != 0) return 1;
  body = strstr(text, "void main0(");
  int ok_neg = body &&
               strstr(text, "g_any64_tg") &&
               strstr(body, "RFL1(") &&
               !strstr(body, "BALLOT64(") &&
               strstr(body, "ANY(m106)") &&
               !strstr(body, "u106");
  if (!ok_neg) {
    fprintf(stderr, "FAIL w64 case tg64_divvcc_keeps_any: expected tg64 with RFL1, 0 BALLOT64, ANY(m106), 0 u106\n");
    free(text);
    return 1;
  }
  free(text);

  // 5a. Negative (ds_read2_b64 writes v[0:3], so v3 becomes DIV => v_readfirstlane on v3 must not promote to W=1):
  const uint32_t w_ds2b64[] = {
    0xd9dc0100u, 0x00000000u,          // ds_read2_b64 v[0:3], v0 offset0:0 offset1:1
    W64_VOP1(2, 2, 256 + 3),           // v_readfirstlane_b32 s2, v3
    W64_SOPC(0, 2, 128),               // s_cmp_eq_u32 s2, 0
    W64_SOPP(5, 1),                    // s_cbranch_scc1 +1
    W64_VOP1(1, 4, 128 + 1),           // v_mov_b32 v4, 1
    W64_SOPP(1, 0),                    // s_endpgm
  };
  if (check_mode("ds_read2_b64_v3_not_w1", GPU_COMPUTE, w_ds2b64, 7, 64, 256, -1)) return 1;

  // 5b. Negative (v_readlane_b32 into s4 of a fullS pair s[4:5] must clear fullS):
  const uint32_t w_rl_fulls[] = {
    W64_SOP1(4, 4, 193),               // s_mov_b64 s[4:5], -1 (fullS)
    W64_VOP3_0(864, 4), W64_VOP3_1(256 + 0, 128, 0), // v_readlane_b32 s4, v0, 0 (E_VOP3 dst=s4 -> clears fullS)
    W64_SOP1(4, 126, 4),               // s_mov_b64 exec, s[4:5] (not fullS -> execDiv=1)
    W64_VOP1(1, 2, 0),                 // v_mov_b32 v2, s0 (ACT_UNIF)
    W64_VOP1(2, 6, 256 + 2),           // v_readfirstlane_b32 s6, v2
    W64_SOPC(0, 6, 128),               // s_cmp_eq_u32 s6, 0
    W64_SOPP(5, 1),                    // s_cbranch_scc1 +1
    W64_VOP1(1, 3, 128 + 1),           // v_mov_b32 v3, 1
    W64_SOPP(1, 0),                    // s_endpgm
  };
  if (check_mode("v_readlane_clears_fulls_not_w1", GPU_COMPUTE, w_rl_fulls, 10, 64, 0, -1)) return 1;

  // 5c. Negative (SDWA with SRC1_ABS bit 29 set and S1 bit 31 clear => src1 is VGPR v0, not SGPR s0):
  const uint32_t w_sdwa_abs[] = {
    W64_VOP2(3, 1, 249, 0),            // v_add_f32_sdwa v1, s0, |v0|
    (0u | (6u << 8) | (6u << 16) | (1u << 23) | (6u << 24) | (1u << 29)),
    W64_VOP1(2, 2, 256 + 1),           // v_readfirstlane_b32 s2, v1 (v1 is DIV)
    W64_SOPC(0, 2, 128),               // s_cmp_eq_u32 s2, 0
    W64_SOPP(5, 1),                    // s_cbranch_scc1 +1
    W64_VOP1(1, 3, 128 + 1),           // v_mov_b32 v3, 1
    W64_SOPP(1, 0),                    // s_endpgm
  };
  if (check_mode("sdwa_src1_abs_not_w1", GPU_COMPUTE, w_sdwa_abs, 7, 64, 0, -1)) return 1;

  // 5d. Negative (VOP3-encoded v_readfirstlane_b32_e64 on divergent v0 must not promote to W=1):
  const uint32_t w_vop3_rfl[] = {
    W64_VOP3_0(386, 2), W64_VOP3_1(256 + 0, 0, 0), // v_readfirstlane_b32_e64 s2, v0
    W64_SOPC(0, 2, 128),               // s_cmp_eq_u32 s2, 0
    W64_SOPP(5, 1),                    // s_cbranch_scc1 +1
    W64_VOP1(1, 3, 128 + 1),           // v_mov_b32 v3, 1
    W64_SOPP(1, 0),                    // s_endpgm
  };
  if (check_mode("vop3_rfl_div_not_w1", GPU_COMPUTE, w_vop3_rfl, 6, 64, 0, -1)) return 1;

  // 5e. Negative (uniform-shrunk exec may be all-0, so VALU write cannot mark v2 ALL_UNIF across widening):
  const uint32_t w_unif_shrink[] = {
    W64_VOP1(1, 2, 256 + 0),           // v_mov_b32 v2, v0 (DIV)
    W64_VOP3_0(194, 106), W64_VOP3_1(0, 128, 0), // v_cmp_eq_u32_e64 vcc, s0, 0 (uniform mask, may be 0)
    W64_SOP1(36, 4, 106),              // s_and_saveexec_b64 s[4:5], vcc (fullS(exec) becomes 0.)
    W64_VOP1(1, 2, 128 + 7),           // v_mov_b32 v2, 7 (ACT_UNIF, not executed if exec==0)
    W64_SOP1(4, 126, 4),               // s_mov_b64 exec, s[4:5] (widens -> demotes v2 back to DIV)
    W64_VOP1(2, 6, 256 + 2),           // v_readfirstlane_b32 s6, v2
    W64_SOPC(0, 6, 128),               // s_cmp_eq_u32 s6, 0
    W64_SOPP(5, 1),                    // s_cbranch_scc1 +1
    W64_VOP1(1, 3, 128 + 1),           // v_mov_b32 v3, 1
    W64_SOPP(1, 0),                    // s_endpgm
  };
  if (check_mode("unif_shrink_exec_valu_not_w1", GPU_COMPUTE, w_unif_shrink, 11, 64, 0, -1)) return 1;

  // 5f. Negative (tg64: VOP3 v_cmpx_lt_u32_e64 writing EXEC must clear execNE so s_cbranch_vccz cannot drop ANY):
  uint32_t w_tg64_vcmp_exec[80];
  uint32_t n_ve = 0;
  for (uint32_t vr = 1; vr <= 56; vr++) w_tg64_vcmp_exec[n_ve++] = W64_VOP1(1, vr, 128 + 1);
  w_tg64_vcmp_exec[n_ve++] = W64_VOP1(2, 2, 256 + 0);     // v_readfirstlane_b32 s2, v0 (forces tg64)
  w_tg64_vcmp_exec[n_ve++] = W64_SOPP(8, 7);              // s_cbranch_execz +7 (proves exec non-empty)
  w_tg64_vcmp_exec[n_ve++] = W64_SOPC(0, 2, 0);           // s_cmp_eq_u32 s2, s0
  w_tg64_vcmp_exec[n_ve++] = W64_SOP2(11, 106, 193, 128); // s_cselect_b64 vcc, -1, 0 (uniform mask)
  w_tg64_vcmp_exec[n_ve++] = W64_VOP3_0(209, 126);        // v_cmpx_lt_u32_e64 exec, 16, v0 (clears execNE)
  w_tg64_vcmp_exec[n_ve++] = W64_VOP3_1(128 + 16, 256 + 0, 0);
  w_tg64_vcmp_exec[n_ve++] = W64_SOP2(15, 106, 126, 106); // s_and_b64 vcc, exec, vcc
  w_tg64_vcmp_exec[n_ve++] = W64_SOPP(6, 1);              // s_cbranch_vccz +1 (must keep ANY barrier)
  w_tg64_vcmp_exec[n_ve++] = W64_VOP1(1, 4, 128 + 2);     // v_mov_b32 v4, 2
  w_tg64_vcmp_exec[n_ve++] = W64_SOPP(1, 0);              // s_endpgm
  text = NULL;
  if (translate_w64("tg64_vcmpx_exec_keeps_any", GPU_COMPUTE, w_tg64_vcmp_exec, n_ve, 64, 0, 64, &text) != 0) return 1;
  body = strstr(text, "void main0(");
  if (!body || !strstr(text, "g_any64_tg") || (!strstr(body, "ANY(m126)") && !strstr(body, "ANY(m106)"))) {
    fprintf(stderr, "FAIL w64 case tg64_vcmpx_exec_keeps_any: expected tg64 keeping ANY barrier\n");
    free(text);
    return 1;
  }
  free(text);

  // 6a. Positive (halfNE via s_cbranch_execz -> ACT_UNIF v_readfirstlane feeds branch -> promotes to W=1):
  const uint32_t w_rfl_halfne_ok[] = {
    W64_VOPC(212, 0, 0),               // v_cmpx_gt_u32 s0, v0 (shrinks exec divergently)
    W64_SOPP(8, 5),                    // s_cbranch_execz +5 (-> s_endpgm; fallthrough has halfNE==1)
    W64_VOP1(1, 2, 0),                 // v_mov_b32 v2, s0 (ACT_UNIF: cv[v2]==1)
    W64_VOP1(2, 6, 256 + 2),           // v_readfirstlane_b32 s6, v2 (halfNE==1, !escapes -> cs[s6]=0)
    W64_SOPC(0, 6, 128),               // s_cmp_eq_u32 s6, 0 (scalar branch)
    W64_SOPP(5, 1),                    // s_cbranch_scc1 +1
    W64_VOP1(1, 3, 128 + 1),           // v_mov_b32 v3, 1
    W64_SOPP(1, 0),                    // s_endpgm
  };
  // 6b. Positive (halfNE preserved across save/restore of EXEC via s_and_saveexec_b64 + s_mov_b64 exec):
  const uint32_t w_rfl_halfne_restore[] = {
    W64_VOPC(212, 0, 0),               // v_cmpx_gt_u32 s0, v0
    W64_SOPP(8, 8),                    // s_cbranch_execz +8 (-> s_endpgm; halfNE==1)
    W64_VOPC(193, 128 + 16, 0),        // v_cmp_lt_u32 vcc, 16, v0
    W64_SOP1(36, 4, 106),              // s_and_saveexec_b64 s[4:5], vcc (neS[4]=1, halfNE=0)
    W64_SOP1(4, 126, 4),               // s_mov_b64 exec, s[4:5] (restores halfNE=1)
    W64_VOP1(1, 2, 0),                 // v_mov_b32 v2, s0 (ACT_UNIF)
    W64_VOP1(2, 6, 256 + 2),           // v_readfirstlane_b32 s6, v2 (halfNE==1)
    W64_SOPC(0, 6, 128),               // s_cmp_eq_u32 s6, 0
    W64_SOPP(5, 1),                    // s_cbranch_scc1 +1
    W64_VOP1(1, 3, 128 + 1),           // v_mov_b32 v3, 1
    W64_SOPP(1, 0),                    // s_endpgm
  };
  // 6c. Negative (halfNE cleared by subsequent s_and_saveexec_b64 without execz -> must not promote to W=1):
  const uint32_t w_rfl_halfne_shrunk[] = {
    W64_VOPC(212, 0, 0),               // v_cmpx_gt_u32 s0, v0
    W64_SOPP(8, 7),                    // s_cbranch_execz +7 (-> s_endpgm; halfNE==1)
    W64_VOPC(193, 128 + 16, 0),        // v_cmp_lt_u32 vcc, 16, v0
    W64_SOP1(36, 4, 106),              // s_and_saveexec_b64 s[4:5], vcc (clears halfNE=0)
    W64_VOP1(1, 2, 0),                 // v_mov_b32 v2, s0 (ACT_UNIF)
    W64_VOP1(2, 6, 256 + 2),           // v_readfirstlane_b32 s6, v2 (halfNE==0)
    W64_SOPC(0, 6, 128),               // s_cmp_eq_u32 s6, 0
    W64_SOPP(5, 1),                    // s_cbranch_scc1 +1
    W64_VOP1(1, 3, 128 + 1),           // v_mov_b32 v3, 1
    W64_SOPP(1, 0),                    // s_endpgm
  };
  // 6d. Negative (s6 escapes s_cbranch_execz merge into MERGE block -> must not promote to W=1):
  const uint32_t w_rfl_halfne_escape[] = {
    W64_VOPC(212, 0, 0),               // v_cmpx_gt_u32 s0, v0
    W64_SOPP(8, 2),                    // s_cbranch_execz +2 (-> MERGE, not end)
    W64_VOP1(1, 2, 0),                 // v_mov_b32 v2, s0
    W64_VOP1(2, 6, 256 + 2),           // v_readfirstlane_b32 s6, v2 (escapes to MERGE)
    W64_SOPC(0, 6, 128),               // MERGE: s_cmp_eq_u32 s6, 0
    W64_SOPP(5, 1),                    // s_cbranch_scc1 +1
    W64_VOP1(1, 3, 128 + 1),           // v_mov_b32 v3, 1
    W64_SOPP(1, 0),                    // s_endpgm
  };
  if (check_mode("rfl_halfne_execz_branch_w1", GPU_COMPUTE, w_rfl_halfne_ok, 8, 64, 0, 0)) return 1;
  if (check_mode("rfl_halfne_save_restore_w1", GPU_COMPUTE, w_rfl_halfne_restore, 11, 64, 0, 0)) return 1;
  if (check_mode("rfl_halfne_shrunk_not_w1", GPU_COMPUTE, w_rfl_halfne_shrunk, 10, 64, 0, -1)) return 1;
  if (check_mode("rfl_halfne_escape_not_w1", GPU_COMPUTE, w_rfl_halfne_escape, 8, 64, 0, -1)) return 1;

  #undef W64_VOP3_0
  #undef W64_VOP3_1
  #undef W64_SOP1
  #undef W64_SOP2
  #undef W64_SOPC
  #undef W64_SOPP
  #undef W64_VOP1
  #undef W64_VOP2
  #undef W64_VOPC
  return 0;
}

static int check_smem_const_case(const char *name, const uint32_t *code, uint32_t words, uint32_t user_words, int exp_const) {
  gpuInit init = {GPU_IN_USER, 0, 0, (uint8_t)user_words, 0};
  gpuProgram p = {
    .stage = GPU_COMPUTE, .code = code, .words = words,
    .flags = GPU_F_WAVE32 | GPU_F_DX10_CLAMP, .float_mode = 0xc0,
    .sgprs = 24, .vgprs = 8, .group = {32, 1, 1},
    .init = &init, .ninit = 1, .user_words = user_words,
  };
  char *text = NULL; size_t len = 0; gpuReflect r = {0}; char why[160] = {0};
  if (gpuTranslate(&p, &text, &len, &r, why) != GPU_OK) {
    fprintf(stderr, "FAIL smem_const case %s: translate refused: %s\n", name, why);
    return 1;
  }
  int got = strstr(text, "#define SLOAD_UPTR const constant uint *") != NULL;
  free(text);
  if (got != exp_const) {
    fprintf(stderr, "FAIL smem_const case %s: got const_smem=%d, expected %d\n", name, got, exp_const);
    return 1;
  }
  return 0;
}

#define VOP1_ENC(op, dst, s0)     ((0x3fu << 25) | ((uint32_t)(dst) << 17) | ((uint32_t)(op) << 9) | (uint32_t)(s0))
#define VOP2_ENC(op, dst, s0, v1) (((uint32_t)(op) << 25) | ((uint32_t)(dst) << 17) | ((uint32_t)(v1) << 9) | (uint32_t)(s0))
#define VOP3_W0(op, dst, clmp)    ((0x35u << 26) | ((uint32_t)(op) << 16) | ((uint32_t)(clmp) << 15) | (uint32_t)(dst))
#define VOP3_W1(s0, s1, s2)       ((uint32_t)(s0) | ((uint32_t)(s1) << 9) | ((uint32_t)(s2) << 18))

static int check_const_smem_and_mulleg(void) {
  #define SMEM_W0(op, dst, base) ((0x3du << 26) | ((uint32_t)(op) << 18) | (((uint32_t)(dst) & 0x7fu) << 6) | (((uint32_t)(base) >> 1) & 0x3fu))
  #define SMEM_W1(off)           ((125u << 25) | ((uint32_t)(off) & 0x1fffffu))
  #define MUBUF_W0(op)           (0xe0000000u | ((uint32_t)(op) << 18))
  #define MUBUF_W1(rs, vd, va)   ((128u << 24) | (((uint32_t)(rs) >> 2) << 16) | ((uint32_t)(vd) << 8) | (uint32_t)(va))
  #define SOP2_ENC(op, dst, s0, s1) ((2u << 30) | ((uint32_t)(op) << 23) | ((uint32_t)(dst) << 16) | ((uint32_t)(s1) << 8) | (uint32_t)(s0))

  // 1a. Positive: read-only CS (no stores) with uniform SMEM -> constant address space.
  const uint32_t s_readonly[] = {
    SMEM_W0(2, 4, 0), SMEM_W1(0),      // s_load_dwordx4 s[4:7], s[0:1], 0
    SMEM_W0(8, 12, 4), SMEM_W1(0),     // s_buffer_load_dword s12, s[4:7], 0
    VOP1_ENC(1, 0, 12),                // v_mov_b32 v0, s12
    0xbf810000u,                       // s_endpgm
  };
  // 1b. Negative: storing CS must stay device even with distinct descriptor slots
  //     (in D3D12, distinct slots can alias the same underlying GPU virtual address).
  const uint32_t s_disjoint_store[] = {
    SMEM_W0(2, 4, 0), SMEM_W1(0),      // s_load_dwordx4 s[4:7], s[0:1], 0
    SMEM_W0(2, 8, 0), SMEM_W1(16),     // s_load_dwordx4 s[8:11], s[0:1], 16
    SMEM_W0(8, 12, 4), SMEM_W1(0),     // s_buffer_load_dword s12, s[4:7], 0
    VOP1_ENC(1, 0, 12),                // v_mov_b32 v0, s12
    MUBUF_W0(28), MUBUF_W1(8, 0, 0),   // buffer_store_dword v0, off, s[8:11], 0
    0xbf810000u,
  };
  // 1c. Negative: global_store_dword -> must stay device.
  const uint32_t s_global_st[] = {
    SMEM_W0(0, 4, 0), SMEM_W1(0),      // s_load_dword s4, s[0:1], 0
    VOP1_ENC(1, 2, 4),                 // v_mov_b32 v2, s4
    0xdc708000u, 0x007d0200u,          // global_store_dword v[0:1], v2, off
    0xbf810000u,
  };
  if (check_smem_const_case("readonly_const", s_readonly, 6, 2, 1)) return 1;
  if (check_smem_const_case("disjoint_slots_store_dev", s_disjoint_store, 10, 2, 0)) return 1;
  if (check_smem_const_case("global_store_dev", s_global_st, 6, 2, 0)) return 1;

  // 2. g_mulleg / g_madleg finite-operand fast path under fast_math=1:
  // a) both finite (float(u) * g_sat(float(u))) -> g_mul
  // b) finite non-zero (select(-1.0f, 1.0f, vcc) * unknown) -> g_mul
  // c) one finite (float(u) * unknown) -> g_mulleg_f1
  // d) v_mad_legacy_f32 with one finite (g_sat(float(u)) * unknown + c) -> g_madleg_f1
  // e) unknown * unknown (v_rcp_f32(x) * s0) -> keeps g_mulleg
  // f) subnormal constant (0x00000001u flushed to 0) * unknown -> keeps g_mulleg_f1 (not g_mul)
  // g) clamp/g_sat on unknown input (may be NaN under relaxed math) -> keeps g_mulleg
  // h) v_med3_f32 on unknown input (may be NaN under relaxed math) -> keeps g_mulleg
  // i) s_denorm_mode invalidates vfb/vfnz -> keeps g_mulleg
  const uint32_t c_mulleg[] = {
    VOP1_ENC(42, 5, 256 + 0),                   // v_rcp_f32 v5, v0 (v5 genuinely unknown/may be Inf/NaN)
    VOP1_ENC(6, 1, 256 + 0),                    // v_cvt_f32_u32 v1, v0 (eb=32)
    VOP3_W0(259, 2, 1), VOP3_W1(256 + 1, 128, 0), // v_add_f32_e64 v2, v1, 0 clamp (v1 finite -> eb=0)
    VOP2_ENC(7, 3, 256 + 1, 2),                 // (a) v_mul_legacy_f32 v3, v1, v2 -> g_mul.
    VOP2_ENC(1, 4, 243, 5),                     // v_cndmask_b32 v4, -1.0f, v5 (v5 unknown -> eb=255)
    VOP3_W0(257, 6, 0), VOP3_W1(243, 242, 106), // v_cndmask_b32_e64 v6, -1.0f, 1.0f, vcc (nz=1)
    VOP2_ENC(7, 7, 256 + 6, 5),                 // (b) v_mul_legacy_f32 v7, v6, v5 -> g_mul.
    VOP2_ENC(7, 8, 256 + 1, 5),                 // (c) v_mul_legacy_f32 v8, v1, v5 -> g_mulleg_f1.
    VOP3_W0(320, 9, 0), VOP3_W1(256 + 2, 256 + 5, 256 + 0), // (d) v_mad_legacy_f32 v9, v2, v5, v0 -> g_madleg_f1.
    VOP1_ENC(42, 10, 256 + 5),                  // v_rcp_f32 v10, v5 (unknown)
    VOP2_ENC(7, 11, 256 + 10, 5),               // (e) v_mul_legacy_f32 v11, v10, v5 -> g_mulleg.
    VOP2_ENC(7, 12, 255, 5), 0x00000001u,       // (f) v_mul_legacy_f32 v12, 0x00000001 (subnormal->0!), v5 -> g_mulleg_f1.
    VOP3_W0(259, 13, 1), VOP3_W1(256 + 5, 128, 0), // v_add_f32_e64 v13, v5, 0 clamp (v5 unknown -> stays unknown)
    VOP2_ENC(7, 14, 256 + 13, 5),               // (g) v_mul_legacy_f32 v14, v13, v5 -> g_mulleg.
    VOP3_W0(343, 15, 0), VOP3_W1(256 + 5, 128, 242), // v_med3_f32 v15, v5, 0.0f, 1.0f (v5 unknown -> stays unknown)
    VOP2_ENC(7, 16, 256 + 15, 5),               // (h) v_mul_legacy_f32 v16, v15, v5 -> g_mulleg.
    (0x17fu << 23) | (37u << 16) | 0xcu,        // s_denorm_mode 0xc (clears vfb/vfnz)
    VOP2_ENC(7, 17, 256 + 1, 5),                // (i) v_mul_legacy_f32 v17, v1, v5 -> g_mulleg.
    0xbf810000u,
  };
  gpuInit init_m = {GPU_IN_USER, 0, 0, 2, 0};
  gpuProgram pm = {
    .stage = GPU_COMPUTE, .code = c_mulleg, .words = (uint32_t)(sizeof(c_mulleg) / 4u),
    .flags = GPU_F_WAVE32 | GPU_F_DX10_CLAMP, .float_mode = 0xc0,
    .sgprs = 8, .vgprs = 20, .group = {32, 1, 1},
    .init = &init_m, .ninit = 1, .user_words = 2,
  };
  gpuOptions opt_fm = { .fast_math = 1 };
  char *text = NULL; size_t len = 0; gpuReflect r = {0}; char why[160] = {0};
  if (gpuTranslateOpts(&pm, &opt_fm, &text, &len, &r, why) != GPU_OK) {
    fprintf(stderr, "FAIL mulleg fast_math case: translate refused: %s\n", why);
    return 1;
  }
  const char *body = strstr(text, "void main0(");
  int ok_m = body &&
             strstr(body, "v3 = as_type<uint>(g_mul(") &&
             strstr(body, "v7 = as_type<uint>(g_mul(") &&
             strstr(body, "v8 = as_type<uint>(g_mulleg_f1(") &&
             strstr(body, "v9 = as_type<uint>(g_madleg_f1(") &&
             strstr(body, "v11 = as_type<uint>(g_mulleg(") &&
             strstr(body, "v12 = as_type<uint>(g_mulleg_f1(") &&
             strstr(body, "v14 = as_type<uint>(g_mulleg(") &&
             strstr(body, "v16 = as_type<uint>(g_mulleg(") &&
             strstr(body, "v17 = as_type<uint>(g_mulleg(");
  if (!ok_m) {
    fprintf(stderr, "FAIL mulleg fast_math case: unexpected lowering in body:\n%s\n", body ? body : "(null)");
    free(text);
    return 1;
  }
  free(text);

  // 3. Negative: with DPP16 bound_ctrl:1, src0.code==256 must not be taken for vfb[0] or make a g_mul of equal operands.
  #define DPP16_BC1(vsrc) ((0xffu << 24) | (1u << 19) | (0xe4u << 8) | (uint32_t)(vsrc))
  const uint32_t c_dpp_mulleg[] = {
    VOP1_ENC(42, 2, 256 + 0),                   // v_rcp_f32 v2, v0 (v2 genuinely unknown)
    VOP1_ENC(42, 4, 256 + 0),                   // v_rcp_f32 v4, v0 (v4 genuinely unknown)
    VOP1_ENC(6, 0, 256 + 0),                    // v_cvt_f32_u32 v0, v0 (vfb[0] = 32)
    VOP1_ENC(1, 1, 250), DPP16_BC1(2),          // v_mov_b32_dpp v1, v2 quad_perm:[0,1,2,3] bound_ctrl:1 (must not copy vfb[0])
    VOP2_ENC(7, 3, 256 + 1, 4),                 // v_mul_legacy_f32 v3, v1, v4 -> must keep g_mulleg.
    VOP2_ENC(7, 5, 250, 4), DPP16_BC1(2),       // v_mul_legacy_f32_dpp v5, v2, v4 bound_ctrl:1 -> must keep g_mulleg.
    VOP2_ENC(7, 6, 250, 0), DPP16_BC1(2),       // v_mul_legacy_f32_dpp v6, v2, v0 bound_ctrl:1 -> must not emit g_mul (v0 finite -> g_mulleg_f1).
    VOP1_ENC(42, 0, 256 + 4),                   // v_rcp_f32 v0, v4 (v0 unknown)
    VOP2_ENC(7, 7, 250, 0), DPP16_BC1(2),       // v_mul_legacy_f32_dpp v7, v2, v0 bound_ctrl:1 -> must keep g_mulleg (no same-op shortcut).
    0xbf810000u,
  };
  gpuProgram pdpp = {
    .stage = GPU_COMPUTE, .code = c_dpp_mulleg, .words = (uint32_t)(sizeof(c_dpp_mulleg) / 4u),
    .flags = GPU_F_WAVE32 | GPU_F_DX10_CLAMP, .float_mode = 0xc0,
    .sgprs = 8, .vgprs = 12, .group = {32, 1, 1},
    .init = &init_m, .ninit = 1, .user_words = 2,
  };
  text = NULL; len = 0; memset(&r, 0, sizeof r); why[0] = 0;
  if (gpuTranslateOpts(&pdpp, &opt_fm, &text, &len, &r, why) != GPU_OK) {
    fprintf(stderr, "FAIL dpp mulleg case: translate refused: %s\n", why);
    return 1;
  }
  body = strstr(text, "void main0(");
  int ok_dpp = body &&
               strstr(body, "v3 = as_type<uint>(g_mulleg(") &&
               strstr(body, "v5 = as_type<uint>(g_mulleg(") &&
               strstr(body, "v6 = as_type<uint>(g_mulleg_f1(") &&
               strstr(body, "v7 = as_type<uint>(g_mulleg(") &&
               !strstr(body, "g_mul(");
  if (!ok_dpp) {
    fprintf(stderr, "FAIL dpp mulleg case: unexpected lowering in body:\n%s\n", body ? body : "(null)");
    free(text);
    return 1;
  }
  free(text);
  #undef DPP16_BC1

  #undef SMEM_W0
  #undef SMEM_W1
  #undef MUBUF_W0
  #undef MUBUF_W1
  #undef SOP2_ENC
  return 0;
}

// Exercise the optimizer with observable bits. All three results go to
// raw memory. Lane zero multiplies -1 by +0, and the MAD addend can be -0.
static int check_v2_mulleg_zero(void) {
  const uint32_t code[] = {
    VOP1_ENC(6, 1, 256),                     // v1 = float(tid)
    VOP2_ENC(7, 2, 243, 1),                  // v2 = mul_legacy(-1, v1)
    VOP2_ENC(7, 3, 257, 1),                  // v3 = mul_legacy(v1, v1)
    VOP3_W0(320, 4, 0), VOP3_W1(243, 257, 0), // v4 = mad_legacy(-1, v1, s0)
    VOP1_ENC(1, 5, 1), VOP1_ENC(1, 6, 2),   // v5:v6 = output address
    (0x37u << 26) | (31u << 18) | (2u << 14), 5u | (2u << 8) | (125u << 16), // global_store_dwordx3
    0xbf810000u
  };
  gpuInit init[] = {{GPU_IN_USER, 0, 0, 3, 0}, {GPU_IN_LOCAL_ID, 1, 0, 1, 0}};
  gpuProgram p = {.stage = GPU_COMPUTE, .code = code, .words = sizeof code / sizeof *code,
                  .flags = GPU_F_WAVE32 | GPU_F_DX10_CLAMP, .float_mode = 0xc0,
                  .sgprs = 8, .vgprs = 8, .group = {32, 1, 1}, .init = init, .ninit = 2, .user_words = 3};
  gpuOptions opt = {.fast_math = 1};
  gpuReflect r = {0};
  char why[160] = {0}, *text = NULL;
  size_t len = 0;
  setenv("XNATIVE_GPUC2", "1", 1);
  setenv("XNATIVE_GPUC2_STRICT", "1", 1);
  if (gpuTranslateOpts(&p, &opt, &text, &len, &r, why) != GPU_OK) {
    fprintf(stderr, "FAIL V2 legacy zero translation %s\n", why);
    return 1;
  }
  const char *body = strstr(text, "void main0(");
  int ok = body && strstr(body, "g_mulleg_f1(") && strstr(body, "g_madleg_f1(") && strstr(body, "g_mul(");
  if (!ok) fprintf(stderr, "FAIL V2 legacy zero guards or square discharge\n%s\n", body ? body : "(null)");
  free(text);
  return !ok;
}

#undef VOP1_ENC
#undef VOP2_ENC
#undef VOP3_W0
#undef VOP3_W1

static int check_shader_env_codegen(void) {
  // Single-point shader env flag parsing + real RDNA2->MSL codegen parity.
  uint32_t f_unset = shaderParseEnvFlags(NULL, NULL, NULL, NULL);
  uint32_t f_tg0   = shaderParseEnvFlags("0", NULL, NULL, NULL);
  uint32_t f_tg1   = shaderParseEnvFlags("1", NULL, NULL, NULL);
  uint32_t f_fd_empty = shaderParseEnvFlags(NULL, "", NULL, NULL);
  uint32_t f_fd_zero  = shaderParseEnvFlags(NULL, "0", NULL, NULL);
  uint32_t f_fd_one   = shaderParseEnvFlags(NULL, "1", NULL, NULL);
  uint32_t f_tw       = shaderParseEnvFlags(NULL, NULL, "1", NULL);
  uint32_t f_hw_rt    = shaderParseEnvFlags(NULL, NULL, NULL, "1");
  uint32_t f_no_rt    = shaderParseEnvFlags(NULL, NULL, NULL, "0");

  if (!(f_unset & SHADER_OPT_ENV_RESOLVED) ||
      f_unset == f_tg0 || f_unset == f_tg1 || f_tg0 == f_tg1) {
    fprintf(stderr, "FAIL F4: TG64 unset/0/1 must parse to 3 distinct flag values (0x%x / 0x%x / 0x%x)\n",
            f_unset, f_tg0, f_tg1);
    return 1;
  }
  if (f_fd_empty != f_unset || f_fd_zero != f_unset || f_fd_one == f_unset || !(f_fd_one & SHADER_OPT_FORCE_DUAL)) {
    fprintf(stderr, "FAIL F4: FORCE_DUAL parsing mismatch (unset=0x%x empty=0x%x zero=0x%x one=0x%x)\n",
            f_unset, f_fd_empty, f_fd_zero, f_fd_one);
    return 1;
  }
  if (f_tw == f_unset || !(f_tw & SHADER_OPT_GPU_TRIPWIRES)) {
    fprintf(stderr, "FAIL F4: GPU_TRIPWIRES=1 did not set SHADER_OPT_GPU_TRIPWIRES\n");
    return 1;
  }
  if (!(f_unset & SHADER_OPT_NO_HW_RT) || f_no_rt != f_unset || f_hw_rt == f_unset || (f_hw_rt & SHADER_OPT_NO_HW_RT)) {
    fprintf(stderr, "FAIL F4: HW_RT_COMPILE default-off/1 parsing mismatch (unset=0x%x 0=0x%x 1=0x%x)\n",
            f_unset, f_no_rt, f_hw_rt);
    return 1;
  }
  const char *tc = shaderToolchainVersion();
  int tc_valid = 0;
  if (tc && *tc && strstr(tc, "InstalledDir:") == NULL) {
    for (const char *p = tc; *p; p++) {
      if (p > tc && (isalnum((unsigned char)p[-1]) || p[-1] == '_')) continue;
      if ((strncasecmp(p, "metal version ", 14) == 0 && isdigit((unsigned char)p[14])) ||
          (strncasecmp(p, "metalfe-", 8) == 0 && isdigit((unsigned char)p[8]))) {
        tc_valid = 1;
        break;
      }
    }
  }
  if (!tc_valid) {
    fprintf(stderr, "FAIL F4: shaderToolchainVersion() invalid or contains ephemeral InstalledDir: '%s'\n", tc ? tc : "(null)");
    return 1;
  }
  // Unresolved-option parity: stray env bits without SHADER_OPT_ENV_RESOLVED are replaced by shaderEnvFlags().
  uint32_t stray = SHADER_OPT_ENGINE_ABI | SHADER_OPT_FAST_MATH | SHADER_OPT_TG64_ON | SHADER_OPT_GPU_TRIPWIRES;
  uint32_t resolved = shaderResolveFlags(stray);
  uint32_t want_resolved = (SHADER_OPT_ENGINE_ABI | SHADER_OPT_FAST_MATH) | shaderEnvFlags();
  if (resolved != want_resolved) {
    fprintf(stderr, "FAIL F4: shaderResolveFlags(0x%x)=0x%x != 0x%x\n", stray, resolved, want_resolved);
    return 1;
  }
  if (shaderResolveFlags(SHADER_OPT_ENGINE_ABI | f_tg0) != (SHADER_OPT_ENGINE_ABI | f_tg0)) {
    fprintf(stderr, "FAIL F4: shaderResolveFlags must preserve explicitly resolved bits\n");
    return 1;
  }

  // Real high-VGPR (>=56) Wave64 compute shader: unset -> tg64, TG64=0 -> dual, FORCE_DUAL="" -> tg64, FORCE_DUAL=1 -> dual.
  #define F4_VOP1(op, vd, s0) ((0x3fu << 25) | ((uint32_t)(vd) << 17) | ((uint32_t)(op) << 9) | (uint32_t)(s0))
  #define F4_SOPP(op, simm)   ((0xbf80u << 16) | ((uint32_t)(op) << 16) | ((uint32_t)(simm) & 0xffffu))
  uint32_t hi_code[64];
  uint32_t hi_n = 0;
  for (uint32_t vr = 1; vr <= 56; vr++) hi_code[hi_n++] = F4_VOP1(1, vr, 128 + 1);
  hi_code[hi_n++] = F4_VOP1(2, 2, 256 + 0); // v_readfirstlane_b32 s2, v0 (forces tg64/dual)
  hi_code[hi_n++] = F4_SOPP(1, 0);          // s_endpgm
  gpuInit init[2] = {{GPU_IN_USER, 0, 0, 2, 0}, {GPU_IN_LOCAL_ID, 1, 0, 1, 0}};
  gpuProgram p_hi = {
    .stage = GPU_COMPUTE, .code = hi_code, .words = hi_n,
    .flags = GPU_F_DX10_CLAMP, .float_mode = 0xc0,
    .sgprs = 16, .vgprs = 64, .group = {64, 1, 1},
    .init = init, .ninit = 2, .user_words = 2,
  };
  uint32_t lo_code[4] = {
    F4_VOP1(1, 1, 128 + 1),
    F4_VOP1(2, 2, 256 + 0),
    F4_SOPP(1, 0),
  };
  gpuProgram p_lo = {
    .stage = GPU_COMPUTE, .code = lo_code, .words = 3,
    .flags = GPU_F_DX10_CLAMP, .float_mode = 0xc0,
    .sgprs = 16, .vgprs = 8, .group = {64, 1, 1},
    .init = init, .ninit = 2, .user_words = 2,
  };
  #undef F4_VOP1
  #undef F4_SOPP

  // Exercise the real shaderParseEnvFlags -> ShaderCompileOpts -> shaderBuildGpuOptions -> gpuTranslateOpts pipeline.
  ShaderCompileOpts so_unset = {.flags = SHADER_OPT_ENGINE_ABI | f_unset};
  ShaderCompileOpts so_tg0   = {.flags = SHADER_OPT_ENGINE_ABI | f_tg0};
  ShaderCompileOpts so_tg1   = {.flags = SHADER_OPT_ENGINE_ABI | f_tg1};
  ShaderCompileOpts so_fd0   = {.flags = SHADER_OPT_ENGINE_ABI | f_fd_empty};
  ShaderCompileOpts so_fd1   = {.flags = SHADER_OPT_ENGINE_ABI | f_fd_one};
  ShaderCompileOpts so_tw    = {.flags = SHADER_OPT_ENGINE_ABI | f_tw};
  ShaderCompileOpts so_nort  = {.flags = SHADER_OPT_ENGINE_ABI | f_no_rt};
  gpuOptions o_unset, o_tg0, o_tg1, o_fd0, o_fd1, o_tw, o_nort;
  shaderBuildGpuOptions(&so_unset, &o_unset);
  shaderBuildGpuOptions(&so_tg0, &o_tg0);
  shaderBuildGpuOptions(&so_tg1, &o_tg1);
  shaderBuildGpuOptions(&so_fd0, &o_fd0);
  shaderBuildGpuOptions(&so_fd1, &o_fd1);
  shaderBuildGpuOptions(&so_tw, &o_tw);
  shaderBuildGpuOptions(&so_nort, &o_nort);
  if (o_unset.tg64_mode != 0u || o_tg0.tg64_mode != 1u || o_tg1.tg64_mode != 2u ||
      o_fd0.force_dual != 0u || o_fd1.force_dual != 1u ||
      o_tw.gpu_tripwires != 1u || o_nort.disable_hw_rt != 1u) {
    fprintf(stderr, "FAIL F4: shaderBuildGpuOptions mapping mismatch\n");
    return 1;
  }

  char *t_unset = NULL, *t_tg0 = NULL, *t_fd0 = NULL, *t_fd1 = NULL, *t_lo_unset = NULL, *t_lo_tg1 = NULL;
  size_t l_unset = 0, l_tg0 = 0, l_fd0 = 0, l_fd1 = 0, l_lo_unset = 0, l_lo_tg1 = 0;
  gpuReflect r = {0};
  char why[160] = {0};
  if (gpuTranslateOpts(&p_hi, &o_unset, &t_unset, &l_unset, &r, why) != GPU_OK ||
      gpuTranslateOpts(&p_hi, &o_tg0, &t_tg0, &l_tg0, &r, why) != GPU_OK ||
      gpuTranslateOpts(&p_hi, &o_fd0, &t_fd0, &l_fd0, &r, why) != GPU_OK ||
      gpuTranslateOpts(&p_hi, &o_fd1, &t_fd1, &l_fd1, &r, why) != GPU_OK ||
      gpuTranslateOpts(&p_lo, &o_unset, &t_lo_unset, &l_lo_unset, &r, why) != GPU_OK ||
      gpuTranslateOpts(&p_lo, &o_tg1, &t_lo_tg1, &l_lo_tg1, &r, why) != GPU_OK) {
    fprintf(stderr, "FAIL F4: gpuTranslateOpts failed: %s\n", why);
    free(t_unset); free(t_tg0); free(t_fd0); free(t_fd1); free(t_lo_unset); free(t_lo_tg1);
    return 1;
  }
  int ok = 1;
  if (!strstr(t_unset, "g_any64_tg") || strstr(t_tg0, "g_any64_tg") || !strstr(t_tg0, "constexpr uint h_ = 0u;")) {
    fprintf(stderr, "FAIL F4: high-VGPR TG64 unset vs =0 did not diverge between tg64 and dual\n");
    ok = 0;
  }
  if (l_fd0 != l_unset || memcmp(t_fd0, t_unset, l_unset) != 0) {
    fprintf(stderr, "FAIL F4: FORCE_DUAL=\"\" must match unset MSL\n");
    ok = 0;
  }
  if (!strstr(t_fd1, "constexpr uint h_ = 0u;") || strstr(t_fd1, "g_any64_tg")) {
    fprintf(stderr, "FAIL F4: FORCE_DUAL=1 did not force dual mode\n");
    ok = 0;
  }
  if (strstr(t_lo_unset, "g_any64_tg") || !strstr(t_lo_tg1, "g_any64_tg")) {
    fprintf(stderr, "FAIL F4: low-VGPR TG64 unset vs =1 did not diverge between dual and tg64\n");
    ok = 0;
  }
  free(t_unset); free(t_tg0); free(t_fd0); free(t_fd1); free(t_lo_unset); free(t_lo_tg1);
  return ok ? 0 : 1;
}

static int run_f4_metallib_probe(void) {
  const char *tc = shaderToolchainVersion();
  if (tc && *tc) {
    fprintf(stderr, "FAIL F4 metallib probe: expected empty toolchain version on bad banner, got '%s'\n", tc);
    return 2;
  }
  const char *msl = "kernel void main0() {}\n";
  uint8_t *lib = NULL;
  size_t len = 0;
  char why[160] = {0};
  if (!metalCompile(msl, strlen(msl), 1, 0, &lib, &len, why) || !lib || !len) {
    fprintf(stderr, "FAIL F4 metallib probe: metalCompile failed: %s\n", why);
    free(lib);
    return 3;
  }
  free(lib);
  return 0;
}

static int check_metallib_cache_bypass(const char *self_exe) {
  // Zero-exit bad Metal version banner must bypass persistent metallib disk cache across processes.
  char cdir[] = "/tmp/xn_f4_mlib_XXXXXX";
  if (!mkdtemp(cdir)) { fprintf(stderr, "FAIL F4: mkdtemp failed\n"); return 1; }
  char sdir[] = "/tmp/xn_f4_mscr_XXXXXX";
  if (!mkdtemp(sdir)) { rmdir(cdir); fprintf(stderr, "FAIL F4: mkdtemp failed\n"); return 1; }

  char script[512], countf[512];
  snprintf(script, sizeof script, "%s/fake_metal.sh", sdir);
  snprintf(countf, sizeof countf, "%s/invocations.txt", sdir);
  FILE *sf = fopen(script, "wb");
  if (!sf) { rmdir(sdir); rmdir(cdir); return 1; }
  fprintf(sf,
          "#!/bin/sh\n"
          "if [ \"$1\" = \"--version\" ]; then\n"
          "  echo 'metal version unavailable'\n"
          "  exit 0\n"
          "fi\n"
          "echo 1 >> '%s'\n"
          "out=''\n"
          "while [ $# -gt 0 ]; do\n"
          "  if [ \"$1\" = \"-o\" ]; then out=\"$2\"; shift 2; else shift; fi\n"
          "done\n"
          "printf 'MTLBFAKE' > \"$out\"\n"
          "exit 0\n",
          countf);
  fclose(sf);
  chmod(script, 0755);

  int ok = 1;
  for (int run = 0; run < 2 && ok; run++) {
    pid_t pid = fork();
    if (pid < 0) { ok = 0; break; }
    if (pid == 0) {
      setenv("XNATIVE_CACHE_DIR", cdir, 1);
      setenv("GPU_METAL", script, 1);
      execl(self_exe, self_exe, "--f4-metallib-probe", (char *)NULL);
      _exit(127);
    }
    int st = 0;
    while (waitpid(pid, &st, 0) < 0) {}
    if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
      fprintf(stderr, "FAIL F4 metallib bypass child %d exited %d\n", run, WIFEXITED(st) ? WEXITSTATUS(st) : -1);
      ok = 0;
    }
  }
  int invocations = 0;
  FILE *cf = fopen(countf, "rb");
  if (cf) {
    char line[32];
    while (fgets(line, sizeof line, cf)) invocations++;
    fclose(cf);
  }
  if (ok && invocations != 2) {
    fprintf(stderr, "FAIL F4 metallib bypass: expected 2 compiler invocations across 2 processes, got %d\n", invocations);
    ok = 0;
  }
  unlink(countf);
  unlink(script);
  rmdir(sdir);
  if (rmdir(cdir) != 0) {
    fprintf(stderr, "FAIL F4 metallib bypass: persistent cache dir %s was not left empty\n", cdir);
    ok = 0;
  }
  return ok ? 0 : 1;
}

int mscAvailable(void);
gpuErr gpuCompileMscOnly(const gpuProgram *p, const gpuOptions *o, gpuResult *r);
static int check_msc_gather(void) {
  // SRV s[0:7], sampler s[8:11], UAV s[12:19]. Store all four taps
  // so the optimizer cannot delete the gather. v1 is a lane-dependent
  // offset, v[2:3] = (0.5, 0.5), v4 = mip 2.
  uint32_t code[] = {
    0xbed80305u, 0xbed90380u, 0xf40c002cu, 0xfa0000c0u,
    0xf408022cu, 0xfa0000e0u, 0xf40c032cu, 0xfa000100u,
    0xbf8cc07fu, 0x7e0402f0u, 0x7e0602f0u, 0x7e0802f4u,
    0, 0, 0xbf8c3f70u, 0xf0201f08u, 0x00030500u, 0xbf810000u
  };
  gpuInit init[] = {{GPU_IN_USER, 0, 0, 6, 0}, {GPU_IN_LOCAL_ID, 1, 0, 1, 0},
                    {GPU_IN_LOCAL_ID, 1, 1, 1, 1}};
  gpuProgram p = {.stage = GPU_COMPUTE, .code = code, .words = sizeof code / sizeof *code,
                  .flags = GPU_F_DX10_CLAMP, .float_mode = 0xc0, .sgprs = 96, .vgprs = 16,
                  .group = {8, 8, 1}, .init = init, .ninit = 3, .user_words = 6};
  gpuOptions opt = {.fast_math = 1, .native_bind = 1, .disable_hw_rt = 1};
  for (unsigned offset = 0; offset <= 1; ++offset) {
    for (unsigned lz = 0; lz <= 1; ++lz) {
      unsigned opcode = (lz ? 71u : 68u) + 16u * offset;
      code[12] = 0xf0000108u | (opcode << 18);
      code[13] = 0x00400500u | (offset ? 1u : 2u);
      gpuResult r = {0};
      gpuErr rc = gpuCompile(&p, &opt, &r);
      int ok = rc == GPU_OK && !!r.msc_abi == lz;
      if (!ok) {
        gpuResult m = {0};
        const gpuErr mrc = gpuCompileMscOnly(&p, &opt, &m); // gpuCompile falls back to MSL and drops the reason
        fprintf(stderr, "FAIL gather opcode %u backend (%d) %s; MSC alone (%d) %s\n", opcode, rc, r.why, mrc, m.why);
        gpuFree(&m);
      }
      gpuFree(&r);
      if (!ok) return 1;
      if (!lz) {
        char *text = NULL, hex[65];
        size_t n = 0;
        uint8_t key[32];
        ok = gpuMetalKey(&p, &opt, &r, key, hex, &text, &n) == GPU_OK &&
             strstr(text, "clamp(rint(") && strstr(text, "g_gather(_gt,") &&
             strstr(text, offset ? "_gl, _go" : "_gl, int2(0)");
        if (!ok) fprintf(stderr, "FAIL explicit gather opcode %u MSL %s\n", opcode, r.why);
        free(text);
        gpuFree(&r);
        if (!ok) return 1;
      }
    }
  }
  return 0;
}

static int check_msc_compute(void) {
  if (!dxPairExchangeBudget(100, 0, 160, 280) || !dxPairExchangeBudget(160, 4, 256, 700) ||
      !dxPairExchangeBudget(64, 1024, 32, 64) || dxPairExchangeBudget(65, 1024, 32, 64) ||
      dxPairExchangeBudget(100, 4, 200, 800) || dxPairExchangeBudget(100, 4, 127, 200) ||
      dxPairExchangeBudget(UINT32_MAX, 0, 256, 300)) {
    fprintf(stderr, "FAIL Wave64 exchange budget\n");
    return 1;
  }
  // Load a 2D UAV descriptor through a user table and take min(tex[x,y], 7).
  // The no-return instruction must retain its atomic R32Uint bind requirement.
  const uint32_t code[] = {
    0xbed80305u, 0xbed90380u, 0xf40c002cu, 0xfa0000c0u,
    0xbf8cc07fu, 0x7e040287u, 0xf0541108u, 0x00000200u, 0xbf810000u
  };
  gpuInit init[] = {{GPU_IN_USER, 0, 0, 6, 0}, {GPU_IN_LOCAL_ID, 1, 0, 1, 0},
                    {GPU_IN_LOCAL_ID, 1, 1, 1, 1}};
  gpuProgram p = {.stage = GPU_COMPUTE, .code = code, .words = sizeof code / sizeof *code,
                  .flags = GPU_F_WAVE32 | GPU_F_DX10_CLAMP, .float_mode = 0xc0,
                  .sgprs = 96, .vgprs = 8, .group = {8, 4, 1}, .init = init, .ninit = 3, .user_words = 6};
  gpuOptions opt = {.fast_math = 1, .native_bind = 1, .disable_hw_rt = 1};
  gpuResult r = {0};
  setenv("XNATIVE_MSC_CS", "1", 1);
  if (check_msc_gather()) return 1;
  gpuErr rc = gpuCompile(&p, &opt, &r);
  const DxilAbi *a = r.msc_abi;
  int ok = rc == GPU_OK && a && r.msc_abi_bytes == sizeof *a && a->gx == 32 &&
           a->n_res_heap == 1 && r.nbind_slots == 1 && a->res_heap[0].bp_slot == 0 &&
           a->res_heap[0].kind == DX_BIND_UAV && a->res_heap[0].dim == 1 &&
           a->res_heap[0].comp_ty == 1 &&
           (a->res_heap[0].atomic_u32 == DX_ATOM_U32 || a->res_heap[0].atomic_u32 == DX_ATOM_U32_ONLY);
  if (!ok) fprintf(stderr, "FAIL Wave32 image_atomic_umin binding (%d) %s\n", rc, r.why);
  gpuFree(&r);
  if (!ok) return 1;

  // Wave64 image_atomic_add with v[0:2] = xyz and v3 = 7. The PS uses
  // the same static descriptor with image_atomic_or and constant xyz.
  uint32_t volume[] = {
    0xbed80305u, 0xbed90380u, 0xf40c002cu, 0xfa0000c0u,
    0xbf8cc07fu, 0x7e060287u, 0xf0441110u, 0x00000300u, 0xbf810000u
  };
  gpuInit xyz[] = {{GPU_IN_USER, 0, 0, 6, 0}, {GPU_IN_LOCAL_ID, 1, 0, 1, 0},
                   {GPU_IN_LOCAL_ID, 1, 1, 1, 1}, {GPU_IN_LOCAL_ID, 1, 2, 1, 2}};
  p.code = volume;
  p.init = xyz;
  p.ninit = 4;
  p.group[0] = p.group[1] = p.group[2] = 4;
  p.flags = GPU_F_DX10_CLAMP;
  setenv("XNATIVE_MSC_PS", "1", 1);
  for (unsigned pixel = 0; pixel < 2; ++pixel) {
    if (pixel) {
      p.stage = GPU_PIXEL;
      p.ninit = 1;
      volume[6] = 0xf0641110u;
    }
    rc = gpuCompile(&p, &opt, &r);
    a = r.msc_abi;
    ok = rc == GPU_OK && a && r.msc_abi_bytes == sizeof *a && a->n_res_heap == 1 &&
         r.nbind_slots == 1 && a->res_heap[0].bp_slot == 0 && a->res_heap[0].kind == DX_BIND_UAV &&
         a->res_heap[0].dim == 2 && a->res_heap[0].comp_ty == 1 &&
         (a->res_heap[0].atomic_u32 == DX_ATOM_U32 || a->res_heap[0].atomic_u32 == DX_ATOM_U32_ONLY);
    if (!ok) fprintf(stderr, "FAIL 3D image_atomic_%s binding (%d) %s\n", pixel ? "or" : "add", rc, r.why);
    gpuFree(&r);
    if (!ok) return 1;

    // The same no-return operation with a two-word payload is a 64-bit image atomic: only 2D umin/umax
    // have a Metal form, so a 3D add/or is refused outright.
    volume[6] |= 0x200u;
    rc = gpuCompile(&p, &opt, &r);
    ok = rc != GPU_OK && !r.msc_abi && strstr(r.why, "atomic64");
    if (!ok) fprintf(stderr, "FAIL wide 3D image atomic refusal (%d) %s\n", rc, r.why);
    gpuFree(&r);
    if (!ok) return 1;
  }
  return !ok;
}

static int check_mesh_clip_vertex_packing(void) {
  // Float clip [[clip_distance]] [1] must be emitted after
  // outputMembers in struct Vertex (both v1 mesh.c and v2 emit2.c) so 16B-aligned
  // float4 user attributes do not incur a 12B alignment hole that inflates Metal's
  // Total mesh size from 31744B to 33280B (> 32768B limit) on 128-vertex meshes.
  // Minimal RDNA2 mesh shader: export pos0 (tgt=12), pos1/clip0 (tgt=13),
  // prim (tgt=20, en=1), and s_endpgm.
  const uint32_t code[] = {
    0xf80000cf, 0x00000000u, // exp pos0 v0, v0, v0, v0
    0xf80000d1, 0x00000000u, // exp pos1 v0, off, off, off (clip[0])
    0xf8000141, 0x00000000u, // exp prim v0, off, off, off
    0xbf810000u,             // s_endpgm
  };
  gpuProgram p = {
    .stage = GPU_MESH, .code = code, .words = (uint32_t)(sizeof(code) / 4u),
    .flags = GPU_F_DX10_CLAMP, .float_mode = 0xc0,
    .sgprs = 16, .vgprs = 218, // >160 forces v1 dual=1 path
    .group = {128, 1, 1}, .mesh_vertices = 128, .mesh_primitives = 128, .mesh_topology = 2,
    .clip_control = 0x400001u, // CLIP0 | bit 0 (1 clip distance)
    .nattr = 15,
  };
  for (unsigned i = 0; i < 15u; i++) p.attr[i].semantic = (uint8_t)(i + 1u);
  gpuOptions opt = {0};
  opt.fast_math = 1;
  opt.compact_attrs = 1;
  opt.extra_attr_mask = 0xfffeu;        // semantics 1..15
  opt.attr_width_a = 0x00000000dbfffffcull; // 13x float4 + 1x split float3 + 1x float2 -> 248B/vtx
  // Check both v1 (vgprs=218 dual) and v2 (vgprs=32, XNATIVE_GPUC2=1) paths.
  setenv("XNATIVE_GPUC2", "1", 1);
  for (int pass = 0; pass < 2; pass++) {
    p.vgprs = pass == 0 ? 218u : 32u;
    p.flags = pass == 0 ? GPU_F_DX10_CLAMP : (GPU_F_WAVE32 | GPU_F_DX10_CLAMP);
    char *text = NULL; size_t len = 0; gpuReflect r = {0}; char why[160] = {0};
    if (gpuTranslateOpts(&p, &opt, &text, &len, &r, why) != GPU_OK) {
      fprintf(stderr, "FAIL mesh clip packing pass=%d: translate failed: %s\n", pass, why);
      return 1;
    }
    const char *sv = strstr(text, "struct Vertex {");
    const char *ev = sv ? strstr(sv, "};") : NULL;
    const char *cl = sv ? strstr(sv, "[[clip_distance]]") : NULL;
    const char *last_user = NULL;
    if (sv && ev) {
      for (const char *q = sv; (q = strstr(q, "[[user(")) != NULL && q < ev; q += 7) last_user = q;
    }
    int ok = sv && ev && cl && cl < ev && last_user && cl > last_user && r.mesh_output_bytes == 31744u;
    if (!ok) {
      fprintf(stderr, "FAIL mesh clip packing pass=%d: clip_after_user=%d mbytes=%u\n",
              pass, (cl && last_user && cl > last_user) ? 1 : 0, r.mesh_output_bytes);
      free(text);
      return 1;
    }
    free(text);
  }
  return 0;
}

int main(int argc, char **argv) {
  if (argc > 1 && strcmp(argv[1], "--f4-metallib-probe") == 0) {
    return run_f4_metallib_probe();
  }
  int neg = (argc > 1 && strcmp(argv[1], "--neg") == 0);
  if (neg) {
    // Seeded negative control: intentionally assert wrong size to prove runner catches failure.
    if (sizeof(GpuEnv) != 92) {
      fprintf(stderr, "test_abi --neg: caught expected mismatch (GpuEnv=%zu != 92)\n", sizeof(GpuEnv));
      return 1;
    }
    return 0;
  }
  if (sizeof(TexJob) != sizeof(ExecConvert) || sizeof(TexJob) != sizeof(GpuConvertJob)) {
    fprintf(stderr, "FAIL: TexJob/ExecConvert/GpuConvertJob mismatch\n");
    return 1;
  }
  if (shaderVerifyAbiLayout() != 0) {
    fprintf(stderr, "FAIL: Rust shaderVerifyAbiLayout() mismatch against gpu_abi.h\n");
    return 1;
  }
  {
    XnRa *ra = xn_ra_create(64);
    if (!ra) { fprintf(stderr, "FAIL: xn_ra_create returned NULL\n"); return 1; }
    XnRaEffect fx[16];
    XnRaOut out = {0};
    XnRaPlacedKey key = { .va = 0x100000000ULL, .bytes = 65536, .width = 128, .height = 128,
                          .format = 87, .layout = 0, .flags = 1, .depth = 1, .mips = 1, .dim = 2, .samples = 1 };
    XnRaViewDesc vd = { .format = 87, .view_type = 2, .base_level = 0, .levels = 1, .base_slice = 0, .slices = 1 };
    if (xn_ra_create_texture(ra, &key, 1, 0, 0, fx, 16, &out) != XN_RA_OK || out.tex_id == 0) {
      fprintf(stderr, "FAIL: xn_ra_create_texture failed\n");
      xn_ra_out_free(&out);
      xn_ra_destroy(ra);
      return 1;
    }
    uint64_t tid = out.tex_id;
    xn_ra_out_free(&out);
    xn_ra_set_user_data(ra, tid, 777u, 0);
    if (xn_ra_bind_view_row(ra, tid, &vd, 1, 1, 2, fx, 16, &out) != XN_RA_OK ||
        out.row_id == 0 || xn_ra_uav_owner_tag(ra, out.row_id) != 777u) {
      fprintf(stderr, "FAIL: xn_ra C FFI smoke test failed\n");
      xn_ra_out_free(&out);
      xn_ra_destroy(ra);
      return 1;
    }
    xn_ra_out_free(&out);
    if (xn_ra_assert_invariants(ra) != XN_RA_OK) {
      fprintf(stderr, "FAIL: xn_ra invariants failed\n");
      xn_ra_destroy(ra);
      return 1;
    }
    xn_ra_destroy(ra);
  }
  if (check_fence_soundness() != 0) return 1;
  if (check_barrier_and_alu_soundness() != 0) return 1;
  if (check_tex_fmt_pixel_vertex() != 0) return 1;
  if (check_wave64_soundness() != 0) return 1;
  if (check_const_smem_and_mulleg() != 0) return 1;
  if (check_shader_env_codegen() != 0) return 1;
  if (check_metallib_cache_bypass(argv[0]) != 0) return 1;
  // Run last because these translations explicitly opt into version 2 and the converter.
  if (check_v2_mulleg_zero() != 0) return 1;
  if (check_mesh_clip_vertex_packing() != 0) return 1;
  // The converter library lies in data/msc, which is not in the repository (XNATIVE_MSC_DYLIB names it).
  const int msc = mscAvailable();
  if (!msc) printf("NOT CHECKED: gather, atomics and binding through MSC, there is no converter library\n");
  if (msc && check_msc_compute() != 0) return 1;
  printf("test_abi: ok (ABI parity + 6/6 FENCE + 6/6 BARRIER + LDS/ALU + TEX/FMT/PS/VS + 19/19 Wave64 W1/tg64 + 3/3 SMEM const + 13/13 mulleg/DPP + V2 signed zero + F4 env/codegen checks verified: GpuEnv=%zu GpuViewRow=%zu GpuSamplerRow=%zu GpuConvertJob=%zu)\n",
         sizeof(GpuEnv), sizeof(GpuViewRow), sizeof(GpuSamplerRow), sizeof(GpuConvertJob));
  return 0;
}
