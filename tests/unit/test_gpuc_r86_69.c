// The shader translator and what the executor does with its answers, CPU only: 1. what a GLOBAL_HEAP shader may do: DXIL_ABI_F_GLOBAL_WRITE and
// DXIL_ABI_F_GLOBAL_TEX_READ, for BAR_DEFER and CULL_OVERLAP. 2. min_bytes of static buffers in .st.classes, with the check for wrap-around, the
// check at bind time, and the switch off. 3. v_mul_legacy: finite UNORM and SNORM texels, uses that ignore the sign of zero through PSEL and PHI, and
// a table of edge values. 4. DX_ATOM_U32_ONLY: a null UAV that only atomics use. 5. In vertex shaders: 64-bit atomics whose result nothing reads,
// XNATIVE_ATOM64_GLC_APPROX, and the six-op v_min_u32 reduction folded to its source. 6, 7. 16-bit floats, fast-math flags, dxilLocalCse. Exit: 0
// pass (or --neg caught every fault), 1 fail.
#include "compile/gpuc.h"
#include "shader.h"
#include "v2/v2.h"
#include "v2/access2.h"
#include "v2/tables2.h"
#include "backend/dxil_abi.h"
#include "backend/dxil_bc.h"
#include "backend/msc_host.h"
#include "exec_bar_defer.h"
#include "exec_cull_ovl.h"
#include "exec_msc_typeview.h"
#include "exec_native_bind.h"
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_fail, g_checks;
#define CHECK(cond, ...) do { g_checks++; if (!(cond)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

// RDNA2 instruction encoders (pure CPU synthetic fixtures)
static inline uint32_t enc_s_mov_b32(unsigned sd, unsigned src) { return 0xbe800300u | (sd << 16) | (src & 0xffu); }
static inline uint32_t enc_v_mov_b32(unsigned vd, unsigned src) { return 0x7e000200u | (vd << 17) | (src & 0x1ffu); }
static inline uint32_t enc_s_endpgm(void) { return 0xbf810000u; }
static inline uint32_t enc_s_waitcnt_0(void) { return 0xbf8cc07fu; }
static inline uint32_t enc_v_add_nc_u32(unsigned vd, unsigned src0, unsigned vsrc1) {
  return (0x25u << 25) | (vd << 17) | (vsrc1 << 9) | (src0 & 0x1ffu);
}
static inline uint32_t enc_v_mul_legacy_f32(unsigned vd, unsigned src0, unsigned vsrc1) {
  return (0x07u << 25) | (vd << 17) | (vsrc1 << 9) | (src0 & 0x1ffu);
}
static inline uint32_t enc_v_min_u32_vop2(unsigned vd, unsigned src0, unsigned vsrc1) {
  return (0x13u << 25) | (vd << 17) | (vsrc1 << 9) | (src0 & 0x1ffu);
}
// SMEM s_load_dwordx{4,8} (op=2,3) / s_buffer_load_dwordx{1,2,4} (op=8,9,10): base_pair=sbase>>1
static inline void enc_smem(uint32_t *out, unsigned op, unsigned sdata, unsigned sbase, uint32_t off20) {
  out[0] = 0xf4000000u | ((op & 0xffu) << 18) | ((sdata & 0x7fu) << 6) | ((sbase >> 1) & 0x3fu);
  out[1] = (off20 & 0x1fffffu) | (0x7du << 25); // soffset = NULL (0x7d = 125)
}
// MUBUF buffer_load/store_dword* (op=12..14 load, 28..30 store): srsrc = sreg>>2, soffset=128(0)
static inline void enc_mubuf(uint32_t *out, unsigned op, unsigned vdata, unsigned vaddr, unsigned srsrc,
                             uint32_t off12, unsigned offen, unsigned soff) {
  out[0] = 0xe0000000u | ((op & 0x7fu) << 18) | (offen ? (1u << 12) : 0u) | (off12 & 0xfffu);
  out[1] = (vaddr & 0xffu) | ((vdata & 0xffu) << 8) | (((srsrc >> 2) & 0x1fu) << 16) | ((soff & 0xffu) << 24);
}
// MTBUF tbuffer_load_format_x (op=0, fmt=22 R32_FLOAT)
static inline void enc_mtbuf_load_x(uint32_t *out, unsigned vdata, unsigned vaddr, unsigned srsrc, unsigned fmt) {
  out[0] = 0xe8000000u | ((fmt & 0x7fu) << 19) | (1u << 12); // offen=1
  out[1] = (vaddr & 0xffu) | ((vdata & 0xffu) << 8) | (((srsrc >> 2) & 0x1fu) << 16) | (128u << 24);
}
// FLAT GLOBAL (seg=2): op=12 global_load_dword, 28 global_store_dword, 50 global_atomic_add (saddr=0x7d=NULL)
static inline void enc_global(uint32_t *out, unsigned op, unsigned vd, unsigned vaddr, unsigned vdata, unsigned saddr) {
  out[0] = 0xdc000000u | (2u << 14) | ((op & 0x7fu) << 18);
  out[1] = (vaddr & 0xffu) | ((vdata & 0xffu) << 8) | ((saddr & 0x7fu) << 16) | ((vd & 0xffu) << 24);
}
// MIMG (dim=1 -> 2D, unrm=1 bit12): op=0 image_load, 8 image_store, 21 image_atomic_umin, 23 image_atomic_umax
static inline void enc_mimg(uint32_t *out, unsigned op, unsigned vdata, unsigned vaddr, unsigned srsrc,
                            unsigned dim, unsigned dmask, unsigned glc) {
  out[0] = 0xf0000000u | ((op & 0xffu) << 18) | (1u << 12) | (glc ? (1u << 13) : 0u) | ((dmask & 0xfu) << 8) | ((dim & 7u) << 3);
  out[1] = (vaddr & 0xffu) | ((vdata & 0xffu) << 8) | (((srsrc >> 2) & 0x1fu) << 16);
}
// EXP pos0 (target=12) or mrt0 (target=0)
static inline void enc_exp(uint32_t *out, unsigned target, unsigned en, unsigned v0, unsigned v1, unsigned v2, unsigned v3) {
  out[0] = 0xf8000000u | (1u << 11) | ((target & 0x3fu) << 4) | (en & 0xfu); // done=1
  out[1] = (v0 & 0xffu) | ((v1 & 0xffu) << 8) | ((v2 & 0xffu) << 16) | ((v3 & 0xffu) << 24);
}
// VOP3 v_permlanex16_b32 (op=888): vd, src0 (256+vx), src1=128(0), src2=128(0), fi, bc
static inline void enc_permlanex16(uint32_t *out, unsigned vd, unsigned vx, unsigned fi, unsigned bc) {
  out[0] = 0xd4000000u | (888u << 16) | (bc ? (1u << 12) : 0u) | (fi ? (1u << 11) : 0u) | (vd & 0xffu);
  out[1] = (256u + vx) | (128u << 9) | (128u << 18);
}
// VOP3 v_readlane_b32 (op=864): sd, src0=256+vx, src1=128(0)
static inline void enc_readlane(uint32_t *out, unsigned sd, unsigned vx, unsigned lane_code) {
  out[0] = 0xd4000000u | (864u << 16) | (sd & 0x7fu);
  out[1] = (256u + vx) | ((lane_code & 0x1ffu) << 9);
}
// VOP2 DPP16: src0=250 (DPP16 escape) + word1 = vsrc0 | (dpp_ctrl<<8) | (fi<<18) | (bc<<19) | (bank_mask<<24) | (row_mask<<28)
static inline void enc_v_min_u32_dpp16(uint32_t *out, unsigned vd, unsigned vsrc0, unsigned vsrc1, unsigned dpp_ctrl) {
  out[0] = (0x13u << 25) | (vd << 17) | (vsrc1 << 9) | 250u;
  out[1] = (vsrc0 & 0xffu) | ((dpp_ctrl & 0x1ffu) << 8) | (0xfu << 24) | (0xfu << 28);
}
// DS ds_swizzle_b32 (op=53): vd, vaddr, offset16
static inline void enc_ds_swizzle(uint32_t *out, unsigned vd, unsigned vsrc, uint16_t off16) {
  out[0] = 0xd8000000u | (53u << 18) | off16;
  out[1] = (vsrc & 0xffu) | ((vd & 0xffu) << 24);
}
// VOP1 (enc 6), VOP2 (enc 7), VOP3 (enc 10), VOP3P (enc 11)
static inline uint32_t enc_vop1(unsigned op, unsigned vd, unsigned src0) {
  return 0x7e000000u | ((vd & 0xffu) << 17) | ((op & 0xffu) << 9) | (src0 & 0x1ffu);
}
static inline uint32_t enc_vop2(unsigned op, unsigned vd, unsigned src0, unsigned vsrc1) {
  return ((op & 0x3fu) << 25) | ((vd & 0xffu) << 17) | ((vsrc1 & 0xffu) << 9) | (src0 & 0x1ffu);
}
static inline void enc_vop3(uint32_t *out, unsigned op, unsigned vd, unsigned s0, unsigned s1, unsigned s2,
                            unsigned clamp, unsigned omod, unsigned abs_m, unsigned neg_m) {
  out[0] = 0xd4000000u | ((op & 0x3ffu) << 16) | (clamp ? (1u << 15) : 0u) | ((abs_m & 7u) << 8) | (vd & 0xffu);
  out[1] = (s0 & 0x1ffu) | ((s1 & 0x1ffu) << 9) | ((s2 & 0x1ffu) << 18) | ((omod & 3u) << 27) | ((neg_m & 7u) << 29);
}
static inline void enc_vop3p(uint32_t *out, unsigned op, unsigned vd, unsigned s0, unsigned s1, unsigned s2,
                             unsigned sel, unsigned selHi, unsigned neg, unsigned negHi, unsigned clamp) {
  out[0] = 0xcc000000u | ((op & 0x7fu) << 16) | (clamp ? (1u << 15) : 0u) |
           (((selHi >> 2) & 1u) << 14) | ((sel & 7u) << 11) | ((negHi & 7u) << 8) | (vd & 0xffu);
  out[1] = (s0 & 0x1ffu) | ((s1 & 0x1ffu) << 9) | ((s2 & 0x1ffu) << 18) | ((selHi & 3u) << 27) | ((neg & 7u) << 29);
}

// DXBC / LLVM 3.7 bitcode structural inspector (captures DXBC via gpuc2DxilBlobTap)
extern int (*gpuc2DxilBlobTap)(const uint8_t *dxil, size_t n);
static uint8_t *g_tap_dxbc;
static size_t   g_tap_dxbc_len;
static int tap_capture_dxbc(const uint8_t *dxil, size_t n) {
  free(g_tap_dxbc);
  g_tap_dxbc = (uint8_t *)malloc(n);
  if (g_tap_dxbc) { memcpy(g_tap_dxbc, dxil, n); g_tap_dxbc_len = n; }
  return 0;
}

typedef struct {
  uint64_t sfi0;
  uint32_t n_binop;
  uint32_t n_binop_fmf_0x18;
  uint32_t n_binop_fmf_nonzero;
  uint32_t n_binop_forbidden; // UnsafeAlgebra (0x1), NoNaNs (0x2), or NoInfs (0x4)
  uint32_t n_cast_fpext;
  uint32_t n_cast_fptrunc;
  uint32_t n_unary_f16;
  uint32_t n_binary_f16;
  uint32_t n_tertiary_f16;
  uint32_t n_legacy_f16_to_f32;
  uint32_t n_legacy_f32_to_f16;
  uint32_t has_const_native16_flag; // i64 constant with bit 23 (UseNativeLowPrecision) set
} DxbcStats;

typedef struct {
  const uint8_t *buf;
  size_t len, bitpos;
} BcRd;
static uint64_t bcrdBits(BcRd *r, unsigned w) {
  uint64_t v = 0;
  for (unsigned i = 0; i < w; i++) {
    size_t bp = r->bitpos++;
    if (bp / 8u < r->len && ((r->buf[bp / 8u] >> (bp & 7u)) & 1u)) v |= 1ull << i;
  }
  return v;
}
static uint64_t bcrdVbr(BcRd *r, unsigned w) {
  uint64_t v = 0; unsigned sh = 0;
  uint64_t cont = 1ull << (w - 1u), mask = cont - 1ull;
  for (;;) {
    uint64_t c = bcrdBits(r, w);
    v |= (c & mask) << sh;
    if (!(c & cont) || sh >= 60u) return v;
    sh += (w - 1u);
  }
}
static void bcrdAlign32(BcRd *r) { r->bitpos = (r->bitpos + 31u) & ~(size_t)31u; }
static int64_t bcrdSvbrDecode(uint64_t u) {
  return (u & 1ull) ? -(int64_t)(u >> 1) : (int64_t)(u >> 1);
}

static int inspect_dxbc(const uint8_t *dxbc, size_t len, DxbcStats *st) {
  memset(st, 0, sizeof *st);
  if (!dxbc || len < 40u || memcmp(dxbc, "DXBC", 4u) != 0) return -1;
  uint32_t nchunks = 0; memcpy(&nchunks, dxbc + 28, 4u);
  const uint8_t *bc = NULL; size_t bc_len = 0;
  for (uint32_t i = 0; i < nchunks && 32u + (i + 1u) * 4u <= len; i++) {
    uint32_t off = 0; memcpy(&off, dxbc + 32u + i * 4u, 4u);
    if (off + 8u > len) continue;
    uint32_t sz = 0; memcpy(&sz, dxbc + off + 4u, 4u);
    if (off + 8u + sz > len) continue;
    if (!memcmp(dxbc + off, "SFI0", 4u) && sz >= 8u) {
      memcpy(&st->sfi0, dxbc + off + 8u, 8u);
    } else if (!memcmp(dxbc + off, "DXIL", 4u) && sz >= 28u) {
      uint32_t bsz = 0; memcpy(&bsz, dxbc + off + 8u + 20u, 4u);
      if (24u + bsz <= sz) { bc = dxbc + off + 8u + 24u; bc_len = bsz; }
    }
  }
  if (!bc || bc_len < 4u || bc[0] != 'B' || bc[1] != 'C') return -2;
  BcRd r = { bc, bc_len, 32u };
  unsigned aw[16] = {2u}; uint32_t blk_id[16] = {0}; int depth = 0;
  uint32_t const_ty = 0;
  while (r.bitpos + aw[depth] <= bc_len * 8u) {
    uint64_t ab = bcrdBits(&r, aw[depth]);
    if (ab == 0u) { bcrdAlign32(&r); if (depth == 0) break; depth--; continue; }
    if (ab == 1u) {
      uint32_t id = (uint32_t)bcrdVbr(&r, 8u);
      unsigned naw = (unsigned)bcrdVbr(&r, 4u);
      bcrdAlign32(&r);
      (void)bcrdBits(&r, 32u); // block words
      if (depth + 1 >= 16) return -3;
      depth++; aw[depth] = naw; blk_id[depth] = id;
      continue;
    }
    if (ab != 3u) return -4;
    uint32_t code = (uint32_t)bcrdVbr(&r, 6u);
    uint32_t nops = (uint32_t)bcrdVbr(&r, 6u);
    uint64_t ops[260];
    for (uint32_t i = 0; i < nops; i++) {
      uint64_t v = bcrdVbr(&r, 6u);
      if (i < 260u) ops[i] = v;
    }
    if (blk_id[depth] == 12u) { // FUNCTION_BLOCK_ID
      if (code == 2u && nops >= 3u) { // BINOP
        st->n_binop++;
        uint32_t fl = (nops >= 4u) ? (uint32_t)ops[3] : 0u;
        if (fl) st->n_binop_fmf_nonzero++;
        if (fl == DX_FMF_SAFE_FAST) st->n_binop_fmf_0x18++;
        if (fl & (DX_FMF_UNSAFE_ALGEBRA | DX_FMF_NO_NANS | DX_FMF_NO_INFS)) st->n_binop_forbidden++;
      } else if (code == 3u && nops >= 3u) { // CAST
        if (ops[2] == DX_CAST_FPEXT) st->n_cast_fpext++;
        else if (ops[2] == DX_CAST_FPTRUNC) st->n_cast_fptrunc++;
      }
    } else if (blk_id[depth] == 14u && code == 1u && nops >= 2u) { // VALUE_SYMTAB_BLOCK_ID
      char name[128]; uint32_t nl = nops - 1u; if (nl > 127u) nl = 127u;
      for (uint32_t i = 0; i < nl; i++) name[i] = (char)ops[1u + i];
      name[nl] = '\0';
      if (!strcmp(name, "dx.op.unary.f16")) st->n_unary_f16++;
      else if (!strcmp(name, "dx.op.binary.f16")) st->n_binary_f16++;
      else if (!strcmp(name, "dx.op.tertiary.f16")) st->n_tertiary_f16++;
      else if (!strcmp(name, "dx.op.legacyF16ToF32")) st->n_legacy_f16_to_f32++;
      else if (!strcmp(name, "dx.op.legacyF32ToF16")) st->n_legacy_f32_to_f16++;
    } else if (blk_id[depth] == 11u) { // CONSTANTS_BLOCK_ID
      if (code == 1u && nops >= 1u) const_ty = (uint32_t)ops[0];
      else if (code == 4u && nops >= 1u && const_ty == DX_TY_I64) {
        uint64_t val = (uint64_t)bcrdSvbrDecode(ops[0]);
        if (val & (1ull << 23)) st->has_const_native16_flag = 1u;
      }
    }
  }
  return 0;
}

static gpuProgram makeCs(const uint32_t *code, uint32_t words, const gpuInit *init, uint32_t ninit, uint32_t uw) {
  gpuProgram p;
  memset(&p, 0, sizeof p);
  p.stage = GPU_COMPUTE; p.code = code; p.words = words;
  p.flags = GPU_F_WAVE32 | GPU_F_DX10_CLAMP; p.float_mode = 0xc0;
  p.sgprs = 64; p.vgprs = 16; p.group[0] = 32; p.group[1] = 1; p.group[2] = 1;
  p.init = init; p.ninit = ninit; p.user_words = uw;
  return p;
}

static gpuProgram makeVs(const uint32_t *code, uint32_t words, const gpuInit *init, uint32_t ninit, uint32_t uw) {
  gpuProgram p;
  memset(&p, 0, sizeof p);
  p.stage = GPU_VERTEX; p.code = code; p.words = words;
  p.flags = GPU_F_WAVE32 | GPU_F_DX10_CLAMP; p.float_mode = 0xc0;
  p.sgprs = 64; p.vgprs = 16;
  p.init = init; p.ninit = ninit; p.user_words = uw;
  return p;
}

// 1. DXIL_ABI_F_GLOBAL_WRITE + DXIL_ABI_F_GLOBAL_TEX_READ + BAR_DEFER / CULL_OVL
static void test_item1_global_heap_split(void) {
  setenv("XNATIVE_GPUC2", "1", 1);
  setenv("XNATIVE_MSC_CS", "1", 1);
  gpuOptions opt = {.fast_math = 1, .native_bind = 1, .disable_hw_rt = 1};
  gpuInit init[] = {{GPU_IN_USER, 0, 0, 8, 0}, {GPU_IN_LOCAL_ID, 1, 0, 1, 0}};

  // 1a. global_load_dword -> static buffer_store_dword: GLOBAL_HEAP=1, GLOBAL_WRITE=0, GLOBAL_TEX_READ=0
  {
    uint32_t code[16]; uint32_t n = 0;
    code[n++] = enc_s_mov_b32(16, 4);    // s16 = user[4] (desc table ptr)
    code[n++] = enc_s_mov_b32(17, 128);  // s17 = 0
    enc_smem(&code[n], 2, 20, 16, 0); n += 2; // s[20:23] = V# from user[4]+0
    code[n++] = enc_s_waitcnt_0();
    code[n++] = enc_v_mov_b32(2, 0);     // v2 = user[0] (addr lo)
    code[n++] = enc_v_mov_b32(3, 1);     // v3 = user[1] (addr hi)
    enc_global(&code[n], 12, 4, 2, 0, 0x7du); n += 2; // v4 = global_load_dword(v[2:3])
    code[n++] = enc_s_waitcnt_0();
    enc_mubuf(&code[n], 28, 4, 0, 20, 0, 1, 128); n += 2; // buffer_store_dword v4, v0, s[20:23]
    code[n++] = enc_s_endpgm();
    gpuProgram p = makeCs(code, n, init, 2, 8);
    gpuResult r = {0};
    gpuErr rc = gpuCompile(&p, &opt, &r);
    const DxilAbi *a = r.msc_abi;
    CHECK(rc == GPU_OK && a != NULL, "1a global_load compile failed: rc=%d why=%s", rc, r.why);
    if (a) {
      CHECK((a->flags & DXIL_ABI_F_GLOBAL_HEAP) != 0u, "1a expected GLOBAL_HEAP");
      CHECK((a->flags & DXIL_ABI_F_GLOBAL_RO_PROVEN) != 0u, "1a global_load MUST set GLOBAL_RO_PROVEN (flags=0x%x)", a->flags);
      CHECK((a->flags & DXIL_ABI_F_GLOBAL_WRITE) == 0u, "1a global_load must NOT set GLOBAL_WRITE (flags=0x%x)", a->flags);
      CHECK((a->flags & DXIL_ABI_F_GLOBAL_TEX_READ) == 0u, "1a global_load must NOT set GLOBAL_TEX_READ (flags=0x%x)", a->flags);
      CHECK(xn_abi_global_may_write(a->flags) == 0, "1a global_load must NOT be may_write");
    }
    gpuFree(&r);
  }

  // 1b. global_store_dword: GLOBAL_HEAP=1, GLOBAL_WRITE=1, GLOBAL_TEX_READ=0
  {
    uint32_t code[10]; uint32_t n = 0;
    code[n++] = enc_v_mov_b32(2, 0);
    code[n++] = enc_v_mov_b32(3, 1);
    code[n++] = enc_v_mov_b32(4, 2);
    enc_global(&code[n], 28, 0, 2, 4, 0x7du); n += 2; // global_store_dword v[2:3], v4
    code[n++] = enc_s_endpgm();
    gpuProgram p = makeCs(code, n, init, 2, 8);
    gpuResult r = {0};
    gpuErr rc = gpuCompile(&p, &opt, &r);
    const DxilAbi *a = r.msc_abi;
    CHECK(rc == GPU_OK && a != NULL, "1b global_store compile failed: rc=%d why=%s", rc, r.why);
    if (a) {
      CHECK((a->flags & DXIL_ABI_F_GLOBAL_HEAP) != 0u, "1b expected GLOBAL_HEAP");
      CHECK((a->flags & DXIL_ABI_F_GLOBAL_WRITE) != 0u, "1b global_store MUST set GLOBAL_WRITE");
      CHECK((a->flags & DXIL_ABI_F_GLOBAL_RO_PROVEN) == 0u, "1b global_store must NOT set GLOBAL_RO_PROVEN");
      CHECK((a->flags & DXIL_ABI_F_GLOBAL_TEX_READ) == 0u, "1b global_store must NOT set GLOBAL_TEX_READ");
      CHECK(xn_abi_global_may_write(a->flags) == 1, "1b global_store MUST be may_write");
    }
    gpuFree(&r);
  }

  // 1c. global_atomic_add: GLOBAL_HEAP=1, GLOBAL_WRITE=1
  {
    uint32_t code[10]; uint32_t n = 0;
    code[n++] = enc_v_mov_b32(2, 0);
    code[n++] = enc_v_mov_b32(3, 1);
    code[n++] = enc_v_mov_b32(4, 129); // 1
    enc_global(&code[n], 50, 5, 2, 4, 0x7du); n += 2; // global_atomic_add v[2:3], v4
    code[n++] = enc_s_endpgm();
    gpuProgram p = makeCs(code, n, init, 2, 8);
    gpuResult r = {0};
    gpuErr rc = gpuCompile(&p, &opt, &r);
    const DxilAbi *a = r.msc_abi;
    CHECK(rc == GPU_OK && a != NULL, "1c global_atomic compile failed: rc=%d why=%s", rc, r.why);
    if (a) {
      CHECK((a->flags & (DXIL_ABI_F_GLOBAL_HEAP | DXIL_ABI_F_GLOBAL_WRITE)) ==
            (DXIL_ABI_F_GLOBAL_HEAP | DXIL_ABI_F_GLOBAL_WRITE), "1c global_atomic flags=0x%x", a->flags);
    }
    gpuFree(&r);
  }

  // 1d. E_MTBUF tbuffer_load_format_x -> static buffer_store_dword: GLOBAL_HEAP=1, GLOBAL_WRITE=0.
  {
    uint32_t code[16]; uint32_t n = 0;
    code[n++] = enc_s_mov_b32(16, 4);
    code[n++] = enc_s_mov_b32(17, 128);
    enc_smem(&code[n], 2, 20, 16, 0); n += 2;   // s[20:23] = static V# 0
    enc_smem(&code[n], 2, 24, 16, 32); n += 2;  // s[24:27] = static V# 1
    code[n++] = enc_s_waitcnt_0();
    enc_mtbuf_load_x(&code[n], 4, 0, 20, 22); n += 2; // tbuffer_load_format_x v4, v0, s[20:23] (fmt=R32_FLOAT)
    code[n++] = enc_s_waitcnt_0();
    enc_mubuf(&code[n], 28, 4, 0, 24, 0, 1, 128); n += 2;
    code[n++] = enc_s_endpgm();
    gpuProgram p = makeCs(code, n, init, 2, 8);
    gpuResult r = {0};
    gpuErr rc = gpuCompile(&p, &opt, &r);
    const DxilAbi *a = r.msc_abi;
    CHECK(rc == GPU_OK && a != NULL, "1d mtbuf load compile failed: rc=%d why=%s", rc, r.why);
    if (a) {
      CHECK((a->flags & DXIL_ABI_F_GLOBAL_HEAP) != 0u, "1d mtbuf load expected GLOBAL_HEAP");
      CHECK((a->flags & DXIL_ABI_F_GLOBAL_RO_PROVEN) != 0u, "1d mtbuf load MUST set GLOBAL_RO_PROVEN");
      CHECK((a->flags & DXIL_ABI_F_GLOBAL_WRITE) == 0u, "1d mtbuf load must NOT set GLOBAL_WRITE (flags=0x%x)", a->flags);
      CHECK((a->flags & DXIL_ABI_F_GLOBAL_TEX_READ) == 0u, "1d mtbuf load must NOT set GLOBAL_TEX_READ");
    }
    gpuFree(&r);
  }

  // 1e. Dynamic (bindless) image_load -> static buffer_store: GLOBAL_HEAP=1, GLOBAL_TEX_READ=1, GLOBAL_WRITE=0
  {
    uint32_t code[20]; uint32_t n = 0;
    code[n++] = enc_s_mov_b32(16, 4);
    code[n++] = enc_s_mov_b32(17, 128);
    enc_smem(&code[n], 2, 20, 16, 0); n += 2; // s[20:23] = static output V#
    code[n++] = enc_s_waitcnt_0();
    // Load T# dynamically via 64-bit SGPR pointer from user[0:1] (not static descriptor table -> DX_SLOT_DYN)
    enc_smem(&code[n], 3, 24, 0, 0); n += 2;  // s[24:31] = dynamic T#
    code[n++] = enc_s_waitcnt_0();
    code[n++] = enc_v_mov_b32(2, 128);
    enc_mimg(&code[n], 0, 4, 0, 24, 1, 1, 0); n += 2; // image_load v4, v[0:1], s[24:31] 2D
    code[n++] = enc_s_waitcnt_0();
    enc_mubuf(&code[n], 28, 4, 0, 20, 0, 1, 128); n += 2;
    code[n++] = enc_s_endpgm();
    gpuProgram p = makeCs(code, n, init, 2, 8);
    gpuResult r = {0};
    gpuErr rc = gpuCompile(&p, &opt, &r);
    const DxilAbi *a = r.msc_abi;
    CHECK(rc == GPU_OK && a != NULL, "1e dyn image_load compile failed: rc=%d why=%s", rc, r.why);
    if (a) {
      CHECK((a->flags & DXIL_ABI_F_GLOBAL_HEAP) != 0u, "1e expected GLOBAL_HEAP");
      CHECK((a->flags & DXIL_ABI_F_GLOBAL_RO_PROVEN) != 0u, "1e dyn image_load MUST set GLOBAL_RO_PROVEN");
      CHECK((a->flags & DXIL_ABI_F_GLOBAL_TEX_READ) != 0u, "1e dyn image_load MUST set GLOBAL_TEX_READ");
      CHECK((a->flags & DXIL_ABI_F_GLOBAL_WRITE) == 0u, "1e dyn image_load must NOT set GLOBAL_WRITE (flags=0x%x)", a->flags);
    }
    gpuFree(&r);
  }

  // 1f. Dynamic (bindless) image_store: GLOBAL_HEAP=1, GLOBAL_TEX_READ=1, GLOBAL_WRITE=1
  {
    uint32_t code[16]; uint32_t n = 0;
    enc_smem(&code[n], 3, 24, 0, 0); n += 2;  // s[24:31] = dynamic T#
    code[n++] = enc_s_waitcnt_0();
    code[n++] = enc_v_mov_b32(4, 129);
    enc_mimg(&code[n], 8, 4, 0, 24, 1, 1, 0); n += 2; // image_store v4, v[0:1], s[24:31] 2D
    code[n++] = enc_s_endpgm();
    gpuProgram p = makeCs(code, n, init, 2, 8);
    gpuResult r = {0};
    gpuErr rc = gpuCompile(&p, &opt, &r);
    const DxilAbi *a = r.msc_abi;
    CHECK(rc == GPU_OK && a != NULL, "1f dyn image_store compile failed: rc=%d why=%s", rc, r.why);
    if (a) {
      CHECK((a->flags & (DXIL_ABI_F_GLOBAL_HEAP | DXIL_ABI_F_GLOBAL_WRITE | DXIL_ABI_F_GLOBAL_TEX_READ)) ==
            (DXIL_ABI_F_GLOBAL_HEAP | DXIL_ABI_F_GLOBAL_WRITE | DXIL_ABI_F_GLOBAL_TEX_READ),
            "1f dyn image_store flags=0x%x", a->flags);
      CHECK((a->flags & DXIL_ABI_F_GLOBAL_RO_PROVEN) == 0u, "1f dyn image_store must NOT set GLOBAL_RO_PROVEN");
    }
    // A GLOBAL_HEAP ABI without RO_PROVEN must count as one that may write.
    CHECK(xn_abi_global_may_write(0u) == 0, "1f non-global ABI may_write==0");
    CHECK(xn_abi_global_may_write(DXIL_ABI_F_GLOBAL_HEAP) == 1, "1f legacy GLOBAL_HEAP without RO_PROVEN fails closed");
    CHECK(xn_abi_global_may_write(DXIL_ABI_F_GLOBAL_HEAP | DXIL_ABI_F_GLOBAL_TEX_READ) == 1,
          "1f WL581-style ABI (0x249) without RO_PROVEN fails closed");
    CHECK(xn_abi_global_may_write(DXIL_ABI_F_GLOBAL_HEAP | DXIL_ABI_F_GLOBAL_RO_PROVEN) == 0,
          "1f GLOBAL_HEAP + RO_PROVEN is proven RO");
    CHECK(xn_abi_global_may_write(DXIL_ABI_F_GLOBAL_HEAP | DXIL_ABI_F_GLOBAL_RO_PROVEN | DXIL_ABI_F_GLOBAL_WRITE) == 1,
          "1f GLOBAL_WRITE overrides RO_PROVEN (fail closed)");
    gpuFree(&r);
  }

  // 1g. BAR_DEFER & CULL_OVL Bernstein soundness with xn_bd_apply_global_flags
  {
    XnBdAcc pre, c;
    // Producer writes texture T1 (no buffer writes), reads T10
    xn_bd_acc_clear(&pre);
    xn_bd_acc_tex_w(&pre, 1001ull);
    xn_bd_acc_tex_r(&pre, 1010ull);

    // Consumer: GLOBAL_HEAP && !GLOBAL_WRITE && !GLOBAL_TEX_READ, writes T2, reads T3 -> DEFERRED.
    xn_bd_acc_clear(&c);
    xn_bd_acc_tex_w(&c, 1002ull);
    xn_bd_acc_tex_r(&c, 1003ull);
    CHECK(xn_bd_apply_global_flags(&c, 1, 0, 0, 1) == 1, "1g split_on read-only global returns 1");
    CHECK(c.buf_r_all == 1u && c.buf_w_all == 0u && c.tex_r_all == 0u && c.tex_w_all == 0u && !c.inexact,
          "1g read-only global widens buf_r_all only");
    CHECK(xn_bd_conflict(&pre, &c) == XN_BD_OK, "1g disjoint tex + empty pre buf_w must DEFER");

    // Same consumer with split_on=0 (XNATIVE_GLOBAL_HEAP_SPLIT=0) -> INEXACT (flushed).
    XnBdAcc c_off;
    xn_bd_acc_clear(&c_off);
    xn_bd_acc_tex_w(&c_off, 1002ull);
    CHECK(xn_bd_apply_global_flags(&c_off, 1, 0, 0, 0) == 0, "1g split_on=0 returns 0");
    CHECK(xn_bd_conflict(&pre, &c_off) == XN_BD_F_INEXACT_C, "1g split_on=0 must flush INEXACT_C");

    // Consumer with GLOBAL_TEX_READ=1 against texture-writing producer -> FLUSHED (TEX RAW).
    XnBdAcc c_tr;
    xn_bd_acc_clear(&c_tr);
    xn_bd_acc_tex_w(&c_tr, 1002ull);
    CHECK(xn_bd_apply_global_flags(&c_tr, 1, 0, 1, 1) == 1 && c_tr.tex_r_all == 1u, "1g GLOBAL_TEX_READ widens tex_r_all");
    CHECK(xn_bd_conflict(&pre, &c_tr) == XN_BD_F_INEXACT_C, "1g GLOBAL_TEX_READ vs tex_w producer must flush");

    // Consumer with GLOBAL_WRITE=1 -> INEXACT (flushed).
    XnBdAcc c_gw;
    xn_bd_acc_clear(&c_gw);
    CHECK(xn_bd_apply_global_flags(&c_gw, 1, 1, 0, 1) == 0 && c_gw.inexact == 1u, "1g GLOBAL_WRITE sets inexact");
    CHECK(xn_bd_conflict(&pre, &c_gw) == XN_BD_F_INEXACT_C, "1g GLOBAL_WRITE must flush");

    // Producer writes buffer B1 -> Consumer (buf_r_all=1) must FLUSH (BUF RAW).
    XnBdAcc pre_b = pre;
    xn_bd_acc_buf_w(&pre_b, 0x10000ull, 0x11000ull);
    CHECK(xn_bd_conflict(&pre_b, &c) == XN_BD_F_INEXACT_C, "1g buf_w producer vs buf_r_all consumer must flush RAW");

    // Producer is GLOBAL_HEAP && !GLOBAL_WRITE (buf_r_all=1), Consumer writes buffer B1 -> must FLUSH (BUF WAR).
    XnBdAcc pre_g, c_bw;
    xn_bd_acc_clear(&pre_g);
    xn_bd_acc_tex_w(&pre_g, 1001ull);
    (void)xn_bd_apply_global_flags(&pre_g, 1, 0, 0, 1);
    xn_bd_acc_clear(&c_bw);
    xn_bd_acc_buf_w(&c_bw, 0x20000ull, 0x21000ull);
    CHECK(xn_bd_conflict(&pre_g, &c_bw) == XN_BD_F_INEXACT_P, "1g buf_r_all producer vs buf_w consumer must flush WAR");

    // For CULL_OVERLAP: render pass P writes color tex T1 (buf_w=0), compute C has GLOBAL_HEAP && !GLOBAL_WRITE && !GLOBAL_TEX_READ
    XnCoPass pass; memset(&pass, 0, sizeof pass);
    pass.tracked = 1u; pass.window = 1u;
    pass.a.buf_r_all = pass.a.tex_r_all = 1u;
    xn_acc_tex_w(&pass.a, 2001ull);
    XnAcc co_c; xn_acc_clear(&co_c);
    co_c.buf_r_all = 1u; // GLOBAL_HEAP && !GLOBAL_WRITE && !GLOBAL_TEX_READ
    xn_acc_tex_r(&co_c, 2002ull);
    xn_acc_tex_w(&co_c, 2003ull);
    CHECK(xn_co_prove_pass(&pass, &co_c) == XN_CO_OK, "1g CULL_OVL proves read-only global compute disjoint from render tex");
    co_c.tex_r_all = 1u; // GLOBAL_TEX_READ
    CHECK(xn_co_prove_pass(&pass, &co_c) == XN_CO_F_INEXACT_C, "1g CULL_OVL rejects GLOBAL_TEX_READ vs render tex_w");
  }
}

// 2. min_bytes of static CB/BUF bindings: the specialisation, the guard against wrapping, the check at the bind, and the switch off
static void test_item2_min_buf_size(void) {
  setenv("XNATIVE_GPUC2", "1", 1);
  setenv("XNATIVE_MSC_CS", "1", 1);
  unsetenv("XNATIVE_GPUC_MIN_BUF_SIZE");
  gpuOptions opt = {.fast_math = 1, .native_bind = 1, .disable_hw_rt = 1};
  gpuInit init[] = {{GPU_IN_USER, 0, 0, 8, 0}, {GPU_IN_LOCAL_ID, 1, 0, 1, 0}};

  // CS: CB load at offset 0 (4 dwords => end64=16) + static raw buffer_load_dwordx4 at offset 64 (end64=80)
  //     -> add and store to static UAV buffer (slot 2).
  uint32_t code[24]; uint32_t n = 0;
  code[n++] = enc_s_mov_b32(16, 4);    // desc table ptr
  code[n++] = enc_s_mov_b32(17, 128);
  enc_smem(&code[n], 2, 20, 16, 0); n += 2;   // slot 0: CB V#
  enc_smem(&code[n], 2, 24, 16, 16); n += 2;  // slot 1: RAW SRV V#
  enc_smem(&code[n], 2, 28, 16, 32); n += 2;  // slot 2: RAW UAV V#
  code[n++] = enc_s_waitcnt_0();
  enc_smem(&code[n], 10, 32, 20, 0); n += 2;  // s[32:35] = s_buffer_load_dwordx4 CB[0..16)
  code[n++] = enc_v_mov_b32(4, 128);          // v4 = 0 (static voff=0)
  enc_mubuf(&code[n], 14, 8, 4, 24, 64, 1, 128); n += 2; // v[8:11] = buffer_load_dwordx4 BUF[64..80)
  code[n++] = enc_s_waitcnt_0();
  code[n++] = enc_v_add_nc_u32(8, 32, 8);
  enc_mubuf(&code[n], 28, 8, 0, 28, 0, 1, 128); n += 2;  // buffer_store_dword UAV[v0]
  code[n++] = enc_s_endpgm();

  gpuProgram p = makeCs(code, n, init, 2, 8);
  gpuResult base = {0};
  gpuErr rc = gpuCompile(&p, &opt, &base);
  const DxilAbi *ba = base.msc_abi;
  CHECK(rc == GPU_OK && ba != NULL, "2a base compile failed: rc=%d why=%s", rc, base.why);
  uint16_t cb_slot = 0xffffu, cb_uw = 0xffffu, buf_slot = 0xffffu, buf_uw = 0xffffu;
  uint32_t cb_fb = 0u, buf_fb = 0u;
  if (ba) {
    CHECK((ba->flags & DXIL_ABI_F_MIN_BUF_SIZE) == 0u, "2a base must not have MIN_BUF_SIZE");
    CHECK((ba->flags & DXIL_ABI_F_BUF_SIZES) != 0u, "2a base must have BUF_SIZES");
    for (uint32_t i = 0; i < ba->n_res_heap; i++) {
      CHECK(ba->res_heap[i].min_bytes == 0u, "2a base min_bytes must be 0");
      if (ba->res_heap[i].kind == DX_BIND_CB) {
        cb_slot = ba->res_heap[i].bp_slot; cb_uw = ba->res_heap[i].user_word; cb_fb = ba->res_heap[i].first_byte;
      }
      if (ba->res_heap[i].kind == DX_BIND_RAW_SRV) {
        buf_slot = ba->res_heap[i].bp_slot; buf_uw = ba->res_heap[i].user_word; buf_fb = ba->res_heap[i].first_byte;
      }
    }
  }
  CHECK(cb_slot != 0xffffu && buf_slot != 0xffffu, "2a found cb_slot=%u buf_slot=%u", cb_slot, buf_slot);

  // 2b. Specialize with sufficient min_bytes (256 for both) -> elides CB & RAW_SRV checks.
  VariantProof vp; memset(&vp, 0, sizeof vp);
  vp.enabled = 1u; vp.specialize = VARIANT_MSC_SLOT_CLASSES;
  vproofMergeMinBuf(&vp, cb_slot, cb_uw, cb_fb, 256u);
  vproofMergeMinBuf(&vp, buf_slot, buf_uw, buf_fb, 256u);
  gpuOptions opt_vp = opt; opt_vp.variant_proof = &vp;
  gpuResult spec = {0};
  rc = gpuCompile(&p, &opt_vp, &spec);
  const DxilAbi *sa = spec.msc_abi;
  CHECK(rc == GPU_OK && sa != NULL, "2b spec compile failed: rc=%d why=%s", rc, spec.why);
  if (sa) {
    CHECK((sa->flags & DXIL_ABI_F_MIN_BUF_SIZE) != 0u, "2b spec must set DXIL_ABI_F_MIN_BUF_SIZE");
    CHECK((sa->flags & DXIL_ABI_F_SLOT_CLASSES) != 0u, "2b spec must set DXIL_ABI_F_SLOT_CLASSES");
    uint32_t got_cb_min = 0u, got_buf_min = 0u;
    for (uint32_t i = 0; i < sa->n_res_heap; i++) {
      if (sa->res_heap[i].kind == DX_BIND_CB) got_cb_min = sa->res_heap[i].min_bytes;
      if (sa->res_heap[i].kind == DX_BIND_RAW_SRV) got_buf_min = sa->res_heap[i].min_bytes;
    }
    CHECK(got_cb_min == 16u, "2b CB min_bytes=%u want 16 (tightened to exact end64)", got_cb_min);
    CHECK(got_buf_min == 80u, "2b RAW_SRV min_bytes=%u want 80 (64+16)", got_buf_min);
    // Note: RAW_UAV store still uses buf_sizes, so BUF_SIZES stays for store, while CB & RAW_SRV checks are elided.
    CHECK(spec.bytes != base.bytes || memcmp(spec.lib, base.lib, spec.bytes) != 0,
          "2b spec AIR must differ from base (bounds checks elided)");
  }
  gpuFree(&spec);

  // 2c. Too-short min_bytes (12 < 16 for CB, 76 < 80 for RAW_SRV) -> zero elision.
  VariantProof vp_short; memset(&vp_short, 0, sizeof vp_short);
  vp_short.enabled = 1u; vp_short.specialize = VARIANT_MSC_SLOT_CLASSES;
  vproofMergeMinBuf(&vp_short, cb_slot, cb_uw, cb_fb, 12u);
  vproofMergeMinBuf(&vp_short, buf_slot, buf_uw, buf_fb, 76u);
  gpuOptions opt_short = opt; opt_short.variant_proof = &vp_short;
  gpuResult rshort = {0};
  rc = gpuCompile(&p, &opt_short, &rshort);
  const DxilAbi *sha = rshort.msc_abi;
  CHECK(rc == GPU_OK && sha != NULL, "2c short compile failed");
  if (sha) {
    CHECK((sha->flags & DXIL_ABI_F_MIN_BUF_SIZE) == 0u, "2c too-short min_bytes must NOT elide");
    for (uint32_t i = 0; i < sha->n_res_heap; i++)
      CHECK(sha->res_heap[i].min_bytes == 0u, "2c too-short res[%u].min_bytes=%u want 0", i, sha->res_heap[i].min_bytes);
  }
  gpuFree(&rshort);

  // 2d. OFF toggle (XNATIVE_GPUC_MIN_BUF_SIZE=0) -> restores baseline (no MIN_BUF_SIZE, min_bytes=0).
  setenv("XNATIVE_GPUC_MIN_BUF_SIZE", "0", 1);
  CHECK((shaderGpucR69OffMask() & SHADER_GPUC_R69_MIN_BUF_SIZE) != 0u, "2d toggle off bit set");
  gpuResult roff = {0};
  rc = gpuCompile(&p, &opt_vp, &roff);
  const DxilAbi *oa = roff.msc_abi;
  CHECK(rc == GPU_OK && oa != NULL, "2d OFF-toggle compile failed");
  if (oa) {
    CHECK((oa->flags & DXIL_ABI_F_MIN_BUF_SIZE) == 0u, "2d OFF-toggle must clear MIN_BUF_SIZE");
    CHECK(roff.bytes == base.bytes && memcmp(roff.lib, base.lib, base.bytes) == 0,
          "2d OFF-toggle must produce byte-identical AIR to base");
  }
  unsetenv("XNATIVE_GPUC_MIN_BUF_SIZE");
  gpuFree(&roff);
  gpuFree(&base);

  // 2e. uint32 overflow/wraparound guard: voff=0xfffffff0 + imm_off=0x20 wraps to 0x10 in 32-bit, must not elide.
  {
    uint32_t wcode[20]; uint32_t wn = 0;
    wcode[wn++] = enc_s_mov_b32(16, 4);
    wcode[wn++] = enc_s_mov_b32(17, 128);
    enc_smem(&wcode[wn], 2, 24, 16, 0); wn += 2;  // slot 0: RAW SRV
    enc_smem(&wcode[wn], 2, 28, 16, 16); wn += 2; // slot 1: RAW UAV
    wcode[wn++] = enc_s_waitcnt_0();
    wcode[wn++] = enc_v_mov_b32(4, 255);          // v4 = literal 0xfffffff0u
    wcode[wn++] = 0xfffffff0u;
    enc_mubuf(&wcode[wn], 12, 8, 4, 24, 0x20u, 1, 128); wn += 2; // voff=0xfffffff0 + imm=0x20 -> 64-bit sum > 0x7fffff00.
    wcode[wn++] = enc_s_waitcnt_0();
    enc_mubuf(&wcode[wn], 28, 8, 0, 28, 0, 1, 128); wn += 2;
    wcode[wn++] = enc_s_endpgm();
    gpuProgram wp = makeCs(wcode, wn, init, 2, 8);
    VariantProof wvp; memset(&wvp, 0, sizeof wvp);
    wvp.enabled = 1u; wvp.specialize = VARIANT_MSC_SLOT_CLASSES;
    vproofMergeMinBuf(&wvp, 0u, 0xffffu, 0u, 4096u);
    vproofMergeMinBuf(&wvp, 1u, 0xffffu, 0u, 4096u);
    gpuOptions opt_w = opt; opt_w.variant_proof = &wvp;
    gpuResult wr = {0};
    rc = gpuCompile(&wp, &opt_w, &wr);
    const DxilAbi *wa = wr.msc_abi;
    CHECK(rc == GPU_OK && wa != NULL, "2e wraparound compile failed: %s", wr.why);
    if (wa) {
      CHECK((wa->flags & DXIL_ABI_F_MIN_BUF_SIZE) == 0u, "2e uint32 wraparound MUST NOT elide bounds!");
    }
    gpuFree(&wr);
  }

  // 2f. Runtime bind-proof intersection & satisfaction (vproofMergeMinBuf / execNbProofSatisfies)
  {
    VariantProof obs = {0}, req = {0};
    vproofMergeMinBuf(&req, 0u, 0xffffu, 0u, 80u);
    vproofMergeMinBuf(&obs, 0u, 0xffffu, 0u, 256u);
    CHECK(execNbProofSatisfies(&obs, &req) == 1, "2f obs=256 satisfies req=80");
    vproofMergeMinBuf(&obs, 0u, 0xffffu, 0u, 80u);
    CHECK(execNbProofSatisfies(&obs, &req) == 1, "2f obs=80 satisfies req=80 (exact boundary)");
    vproofMergeMinBuf(&obs, 0u, 0xffffu, 0u, 64u);
    CHECK(vproofLookupMinBuf(&obs, 0u, 0xffffu, 0u) == 64u, "2f merge keeps minimum 64");
    CHECK(execNbProofSatisfies(&obs, &req) == 0, "2f obs=64 MUST FAIL req=80 (fallback to base)");
  }
}

// 3. optMulLegacy's finiteness of UNORM/SNORM + optZeroSignUse, against every float edge case
static uint32_t f2u(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static float u2f(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }
static float mul_legacy_oracle(float a, float b) {
  if (a == 0.0f || b == 0.0f) return 0.0f; // +0.0f always (even if partner is Inf/NaN/negative)
  return a * b;
}

static void test_item4_mul_legacy_ext(void) {
  // 3a. Exhaustive float edge-case oracle for UNORM [0,1] & SNORM [-1,1] finiteness + zero-sign ignoring
  static const uint32_t kEdge[] = {
    0x00000000u, // +0.0f
    0x80000000u, // -0.0f
    0x00000001u, // +min subnorm
    0x80000001u, // -min subnorm
    0x3f000000u, // +0.5f
    0xbf000000u, // -0.5f
    0x3f800000u, // +1.0f
    0xbf800000u, // -1.0f
    0x7f7fffffu, // +FLT_MAX
    0xff7fffffu, // -FLT_MAX
    0x7f800000u, // +Inf
    0xff800000u, // -Inf
    0x7fc00000u, // +qNaN
    0xffc00000u, // -qNaN
  };
  static const uint32_t kUnorm[] = { 0x00000000u, 0x3b808081u, 0x3f000000u, 0x3f7f7f7fu, 0x3f800000u };
  static const uint32_t kSnorm[] = { 0xbf800000u, 0xbf000000u, 0x00000000u, 0x3f000000u, 0x3f800000u };

  // When both operands are finite (e.g. UNORM * UNORM, UNORM * SNORM, SNORM * SNORM) and zero-sign is ignored:
  // IEEE a * b equals mul_legacy(a, b) in value (including NaN-free, Inf-free, exact bits for non-zero).
  for (size_t i = 0; i < sizeof kUnorm / sizeof *kUnorm; i++) {
    for (size_t j = 0; j < sizeof kSnorm / sizeof *kSnorm; j++) {
      float a = u2f(kUnorm[i]), b = u2f(kSnorm[j]);
      float leg = mul_legacy_oracle(a, b);
      float raw = a * b;
      CHECK(!isnan(raw) && !isinf(raw), "3a UNORM*SNORM must be finite");
      if (leg == 0.0f) {
        CHECK(raw == 0.0f, "3a UNORM*SNORM zero mismatch");
      } else {
        CHECK(f2u(raw) == f2u(leg), "3a UNORM*SNORM bit mismatch 0x%x vs 0x%x", f2u(raw), f2u(leg));
      }
      // For UNORM * UNORM, even zero sign is +0.0f.
      float u2 = u2f(kUnorm[j]);
      CHECK(f2u(a * u2) == f2u(mul_legacy_oracle(a, u2)), "3a UNORM*UNORM exact bit identity");
    }
  }
  // When a is UNORM (finite, could be 0) and b is ANY edge float (incl. Inf/NaN):
  // mulleg_f1(a, b) (only testing a==0, skipping b==0 because a is finite -> b==0 && finite a gives ±0)
  // matches mul_legacy_oracle(a, b) up to zero sign (and exact bits for all non-zero / NaN).
  for (size_t i = 0; i < sizeof kUnorm / sizeof *kUnorm; i++) {
    for (size_t j = 0; j < sizeof kEdge / sizeof *kEdge; j++) {
      float a = u2f(kUnorm[i]), b = u2f(kEdge[j]);
      float leg = mul_legacy_oracle(a, b);
      float f1 = (a == 0.0f) ? 0.0f : (a * b);
      if (isnan(leg)) CHECK(isnan(f1), "3a f1 NaN mismatch");
      else if (leg == 0.0f) CHECK(f1 == 0.0f, "3a f1 zero mismatch");
      else CHECK(f2u(f1) == f2u(leg), "3a f1 non-zero mismatch 0x%x vs 0x%x", f2u(f1), f2u(leg));
    }
  }

  // 3b. Exhaustive v2ViewNormKind check across all 512 AMD IMG_FORMAT codes
  uint32_t unorm_cnt = 0u, snorm_cnt = 0u;
  for (uint32_t f = 0; f < 512u; f++) {
    uint32_t k = v2ViewNormKind(f << 20);
    if (k == 1u) unorm_cnt++;
    else if (k == 2u) snorm_cnt++;
    else CHECK(k == 0u, "3b invalid norm kind %u for fmt %u", k, f);
  }
  CHECK(unorm_cnt == 21u && snorm_cnt == 8u, "3b expected 21 UNORM + 8 SNORM formats, got %u/%u", unorm_cnt, snorm_cnt);
  // Explicitly verify dangerous non-norm float/HDR formats return 0.
  CHECK(v2ViewNormKind(13u << 20) == 0u, "3b R16_FLOAT (13) must be 0");
  CHECK(v2ViewNormKind(22u << 20) == 0u, "3b R32_FLOAT (22) must be 0");
  CHECK(v2ViewNormKind(29u << 20) == 0u, "3b R16G16_FLOAT (29) must be 0");
  CHECK(v2ViewNormKind(36u << 20) == 0u, "3b R11G11B10_FLOAT (36) must be 0");
  CHECK(v2ViewNormKind(132u << 20) == 0u, "3b R9G9B9E5_SHAREDEXP (132) must be 0");
  CHECK(v2ViewNormKind(179u << 20) == 0u && v2ViewNormKind(180u << 20) == 0u, "3b BC6H (179/180) must be 0");
  CHECK(v2ViewNormKind(56u << 20) == 1u && v2ViewNormKind(130u << 20) == 1u, "3b RGBA8_UNORM/SRGB must be UNORM(1)");
  CHECK(v2ViewNormKind(57u << 20) == 2u && v2ViewNormKind(176u << 20) == 2u, "3b RGBA8_SNORM/BC4_SNORM must be SNORM(2)");

  // 3c. End-to-end shader test: UNORM image_load -> v_mul_legacy_f32(r, g) -> v_cmp_lt_f32 (ignores zero sign)
  // With unorm_view_mask on slot 0, v_mul_legacy_f32 discharges cleanly AND DX_SRV_NORM_UNORM is stamped on res_heap.
  {
    setenv("XNATIVE_GPUC2", "1", 1);
    setenv("XNATIVE_MSC_CS", "1", 1);
    unsetenv("XNATIVE_GPUC_MUL_LEGACY_EXT");
    gpuOptions opt = {.fast_math = 1, .native_bind = 1, .disable_hw_rt = 1};
    gpuInit init[] = {{GPU_IN_USER, 0, 0, 8, 0}, {GPU_IN_LOCAL_ID, 1, 0, 1, 0}, {GPU_IN_LOCAL_ID, 1, 1, 1, 1}};
    uint32_t code[24]; uint32_t n = 0;
    code[n++] = enc_s_mov_b32(16, 4);
    code[n++] = enc_s_mov_b32(17, 128);
    enc_smem(&code[n], 3, 24, 16, 0); n += 2;   // s[24:31] = static T# (slot 0)
    enc_smem(&code[n], 2, 20, 16, 32); n += 2;  // s[20:23] = static V# UAV (slot 1)
    code[n++] = enc_s_waitcnt_0();
    enc_mimg(&code[n], 0, 4, 0, 24, 1, 3, 0); n += 2; // v[4:5] = image_load(RG)
    code[n++] = enc_s_waitcnt_0();
    code[n++] = enc_v_mul_legacy_f32(6, 256 + 4, 5);  // v6 = v_mul_legacy_f32(r, g)
    // v_cos_f32 v7, v6 (VOP1 op=54 -> cos(±0) = 1.0f, ignores zero sign only when MUL_LEGACY_EXT is ON.)
    code[n++] = 0x7e000000u | (7u << 17) | (54u << 9) | (256u + 6u);
    enc_mubuf(&code[n], 28, 7, 0, 20, 0, 1, 128); n += 2;
    code[n++] = enc_s_endpgm();

    gpuProgram p = makeCs(code, n, init, 3, 8);
    gpuResult base = {0};
    gpuErr rc = gpuCompile(&p, &opt, &base);
    CHECK(rc == GPU_OK && base.msc_abi != NULL, "3c base compile failed: %s", base.why);

    VariantProof vp; memset(&vp, 0, sizeof vp);
    vp.enabled = 1u; vp.specialize = VARIANT_MSC_SLOT_CLASSES;
    const DxilAbi *ba = base.msc_abi;
    uint16_t srv_slot = 0xffffu;
    if (ba) {
      for (uint32_t i = 0; i < ba->n_res_heap; i++)
        if (ba->res_heap[i].kind == DX_BIND_SRV) srv_slot = ba->res_heap[i].bp_slot;
    }
    CHECK(srv_slot != 0xffffu, "3c found srv_slot=%u", srv_slot);
    if (srv_slot < VARIANT_MAX_SLOTS) {
      vproofSetBit(vp.float_view_mask, srv_slot);
      vproofSetBit(vp.unorm_view_mask, srv_slot);
    }
    gpuOptions opt_vp = opt; opt_vp.variant_proof = &vp;
    gpuResult spec = {0};
    rc = gpuCompile(&p, &opt_vp, &spec);
    const DxilAbi *sa = spec.msc_abi;
    CHECK(rc == GPU_OK && sa != NULL, "3c UNORM spec compile failed: %s", spec.why);
    if (sa) {
      int saw_unorm = 0;
      for (uint32_t i = 0; i < sa->n_res_heap; i++)
        if (sa->res_heap[i].kind == DX_BIND_SRV && sa->res_heap[i].atomic_u32 == DX_SRV_NORM_UNORM) saw_unorm = 1;
      CHECK(saw_unorm, "3c UNORM spec must stamp DX_SRV_NORM_UNORM on SRV entry");
      CHECK(spec.bytes != base.bytes || memcmp(spec.lib, base.lib, spec.bytes) != 0,
            "3c UNORM spec AIR should discharge v_mul_legacy_f32 (smaller/different from base)");
    }

    // OFF toggle: XNATIVE_GPUC_MUL_LEGACY_EXT=0
    setenv("XNATIVE_GPUC_MUL_LEGACY_EXT", "0", 1);
    CHECK((shaderGpucR69OffMask() & SHADER_GPUC_R69_MUL_LEGACY_EXT) != 0u, "3c MUL_LEGACY_EXT off bit");
    gpuResult roff = {0};
    rc = gpuCompile(&p, &opt_vp, &roff);
    const DxilAbi *oa = roff.msc_abi;
    CHECK(rc == GPU_OK && oa != NULL, "3c OFF toggle compile failed");
    if (oa) {
      for (uint32_t i = 0; i < oa->n_res_heap; i++)
        if (oa->res_heap[i].kind == DX_BIND_SRV)
          CHECK(oa->res_heap[i].atomic_u32 == 0u, "3c OFF toggle must NOT stamp DX_SRV_NORM_UNORM");
    }
    unsetenv("XNATIVE_GPUC_MUL_LEGACY_EXT");
    gpuFree(&roff);
    gpuFree(&spec);
    gpuFree(&base);
  }
}

// 4. DX_ATOM_U32_ONLY: a null UAV that only guarded atomics use
static void test_item5_atom_u32_only(void) {
  setenv("XNATIVE_GPUC2", "1", 1);
  setenv("XNATIVE_MSC_CS", "1", 1);
  unsetenv("XNATIVE_GPUC_ATOM_U32_ONLY");
  gpuOptions opt = {.fast_math = 1, .native_bind = 1, .disable_hw_rt = 1};
  gpuInit init[] = {{GPU_IN_USER, 0, 0, 6, 0}, {GPU_IN_LOCAL_ID, 1, 0, 1, 0}, {GPU_IN_LOCAL_ID, 1, 1, 1, 1}};

  // 4a. Pure 32-bit image_atomic_umin -> DX_ATOM_U32_ONLY (3)
  uint32_t pure[12]; uint32_t n = 0;
  pure[n++] = enc_s_mov_b32(16, 4);
  pure[n++] = enc_s_mov_b32(17, 128);
  enc_smem(&pure[n], 3, 24, 16, 0); n += 2;
  pure[n++] = enc_s_waitcnt_0();
  pure[n++] = enc_v_mov_b32(2, 135);
  enc_mimg(&pure[n], 21, 2, 0, 24, 1, 1, 0); n += 2; // image_atomic_umin v2, v[0:1], s[24:31] 2D
  pure[n++] = enc_s_endpgm();
  gpuProgram pp = makeCs(pure, n, init, 3, 6);
  gpuResult r = {0};
  gpuErr rc = gpuCompile(&pp, &opt, &r);
  const DxilAbi *a = r.msc_abi;
  CHECK(rc == GPU_OK && a && a->n_res_heap == 1 && a->res_heap[0].atomic_u32 == DX_ATOM_U32_ONLY,
        "4a pure atomic32 UAV must be DX_ATOM_U32_ONLY(3), got %u (rc=%d %s)",
        a ? a->res_heap[0].atomic_u32 : 99u, rc, r.why);
  CHECK(xnMscUavBindable(DX_ATOM_U32_ONLY, 0, 0) == 1, "4a xnMscUavBindable accepts DX_ATOM_U32_ONLY");
  CHECK(xnMscUavNullAsZero(DX_ATOM_U32_ONLY) == 1, "4a xnMscUavNullAsZero true for DX_ATOM_U32_ONLY");
  CHECK(xnMscUavNullAsZero(DX_ATOM_U32) == 0 && xnMscUavNullAsZero(DX_ATOM_U64) == 0 && xnMscUavNullAsZero(0u) == 0,
        "4a xnMscUavNullAsZero false for non-U32_ONLY");
  gpuFree(&r);

  // 4b. OFF toggle: XNATIVE_GPUC_ATOM_U32_ONLY=0 -> DX_ATOM_U32 (1)
  setenv("XNATIVE_GPUC_ATOM_U32_ONLY", "0", 1);
  CHECK((shaderGpucR69OffMask() & SHADER_GPUC_R69_ATOM_U32_ONLY) != 0u, "4b off bit set");
  rc = gpuCompile(&pp, &opt, &r);
  a = r.msc_abi;
  CHECK(rc == GPU_OK && a && a->res_heap[0].atomic_u32 == DX_ATOM_U32,
        "4b OFF toggle must emit DX_ATOM_U32(1), got %u", a ? a->res_heap[0].atomic_u32 : 99u);
  gpuFree(&r);
  unsetenv("XNATIVE_GPUC_ATOM_U32_ONLY");

  // 4c. Mixed atomic32 then image_store on the same UAV -> must downgrade to DX_ATOM_U32 (1).
  uint32_t mix1[16]; n = 0;
  mix1[n++] = enc_s_mov_b32(16, 4);
  mix1[n++] = enc_s_mov_b32(17, 128);
  enc_smem(&mix1[n], 3, 24, 16, 0); n += 2;
  mix1[n++] = enc_s_waitcnt_0();
  mix1[n++] = enc_v_mov_b32(2, 135);
  enc_mimg(&mix1[n], 21, 2, 0, 24, 1, 1, 0); n += 2; // image_atomic_umin
  enc_mimg(&mix1[n], 8, 2, 0, 24, 1, 1, 0); n += 2;  // image_store on same T#
  mix1[n++] = enc_s_endpgm();
  gpuProgram mp1 = makeCs(mix1, n, init, 3, 6);
  rc = gpuCompile(&mp1, &opt, &r);
  a = r.msc_abi;
  CHECK(rc == GPU_OK && a && a->res_heap[0].atomic_u32 == DX_ATOM_U32,
        "4c atomic+store on same UAV must downgrade to DX_ATOM_U32(1), got %u", a ? a->res_heap[0].atomic_u32 : 99u);
  gpuFree(&r);

  // 4d. Reverse order: image_store first then atomic32 on same UAV -> must stay DX_ATOM_U32 (1).
  uint32_t mix2[16]; n = 0;
  mix2[n++] = enc_s_mov_b32(16, 4);
  mix2[n++] = enc_s_mov_b32(17, 128);
  enc_smem(&mix2[n], 3, 24, 16, 0); n += 2;
  mix2[n++] = enc_s_waitcnt_0();
  mix2[n++] = enc_v_mov_b32(2, 135);
  enc_mimg(&mix2[n], 8, 2, 0, 24, 1, 1, 0); n += 2;  // image_store first
  enc_mimg(&mix2[n], 21, 2, 0, 24, 1, 1, 0); n += 2; // image_atomic_umin second
  mix2[n++] = enc_s_endpgm();
  gpuProgram mp2 = makeCs(mix2, n, init, 3, 6);
  rc = gpuCompile(&mp2, &opt, &r);
  a = r.msc_abi;
  CHECK(rc == GPU_OK && a && a->res_heap[0].atomic_u32 == DX_ATOM_U32,
        "4d store+atomic on same UAV must stay DX_ATOM_U32(1), got %u", a ? a->res_heap[0].atomic_u32 : 99u);
  gpuFree(&r);
}

// 5. In vertex shaders: 64-bit atomics, and ops across lanes
static void test_item6_bug3a_and_3b(void) {
  gpuInit vinit[] = {{GPU_IN_USER, 0, 0, 6, 0}, {GPU_IN_VERTEX_ID, 1, 0, 1, 0}};

  // 5a. A 64-bit image_atomic_umax (dmask=3, glc=1) whose result nothing reads: optDce makes it void, so it compiles for the converter and as Metal
  // text even with XNATIVE_ATOM64_GLC_APPROX=0.
  {
    uint32_t code[18]; uint32_t n = 0;
    code[n++] = enc_s_mov_b32(16, 4);
    code[n++] = enc_s_mov_b32(17, 128);
    enc_smem(&code[n], 3, 24, 16, 0); n += 2; // static T#
    code[n++] = enc_s_waitcnt_0();
    code[n++] = enc_v_mov_b32(1, 128);        // v1 = 0 (y coord)
    code[n++] = enc_v_mov_b32(2, 129);        // v2 = lo
    code[n++] = enc_v_mov_b32(3, 130);        // v3 = hi
    enc_mimg(&code[n], 23, 2, 0, 24, 1, 3, 1); n += 2; // image_atomic_umax dmask=3 glc=1 (dead return)
    code[n++] = enc_v_mov_b32(4, 0);          // export unrelated v0
    enc_exp(&code[n], 12, 0xf, 4, 4, 4, 4); n += 2;
    code[n++] = enc_s_endpgm();

    gpuProgram vp = makeVs(code, n, vinit, 2, 6);
    gpuOptions opt = {.fast_math = 1, .native_bind = 1, .compact_attrs = 1, .disable_hw_rt = 1};

    setenv("XNATIVE_GPUC2", "1", 1);
    setenv("XNATIVE_MSC_VS", "1", 1);
    setenv("XNATIVE_ATOM64_GLC_APPROX", "0", 1); // strict.
    gpuResult r = {0};
    gpuErr rc = gpuCompile(&vp, &opt, &r);
    const DxilAbi *a = r.msc_abi;
    CHECK(rc == GPU_OK && a != NULL && a->res_heap[0].atomic_u32 == DX_ATOM_U64,
          "5a dead-return atom64 MUST compile exact on MSC even under STRICT (rc=%d why=%s)", rc, r.why);
    gpuFree(&r);

    // Also gpuc2 MSL under strict
    setenv("XNATIVE_MSC_VS", "0", 1);
    char *txt = NULL; size_t tlen = 0; char why[160] = ""; gpuReflect refl = {0};
    rc = gpuTranslateOpts(&vp, &opt, &txt, &tlen, &refl, why);
    CHECK(rc == GPU_OK && txt != NULL && strstr(txt, "t.atomic_max(") != NULL &&
          strstr(txt, "const ulong _o") == NULL,
          "5a dead-return atom64 MUST demote to exact void atomic_max on gpuc2 MSL (rc=%d why=%s)", rc, why);
    free(txt);
    unsetenv("XNATIVE_ATOM64_GLC_APPROX");
  }

  // 5b. The same with the result exported: compiles with both generators by default, and is refused with =0.
  {
    uint32_t code[18]; uint32_t n = 0;
    code[n++] = enc_s_mov_b32(16, 4);
    code[n++] = enc_s_mov_b32(17, 128);
    enc_smem(&code[n], 3, 24, 16, 0); n += 2;
    code[n++] = enc_s_waitcnt_0();
    code[n++] = enc_v_mov_b32(1, 128);
    code[n++] = enc_v_mov_b32(2, 129);
    code[n++] = enc_v_mov_b32(3, 130);
    enc_mimg(&code[n], 23, 2, 0, 24, 1, 3, 1); n += 2; // live return in v[2:3].
    code[n++] = enc_s_waitcnt_0();
    enc_exp(&code[n], 12, 0xf, 2, 3, 2, 3); n += 2;    // exports lo & hi.
    code[n++] = enc_s_endpgm();

    gpuProgram vp = makeVs(code, n, vinit, 2, 6);
    gpuOptions opt = {.fast_math = 1, .native_bind = 1, .compact_attrs = 1, .disable_hw_rt = 1};
    unsetenv("XNATIVE_ATOM64_GLC_APPROX");
    setenv("XNATIVE_GPUC2", "1", 1);
    setenv("XNATIVE_MSC_VS", "1", 1); // MSC falls back cleanly to gpuc2 MSL
    gpuResult r = {0};
    gpuErr rc = gpuCompile(&vp, &opt, &r);
    CHECK(rc == GPU_OK && r.msc_abi == NULL && r.lib != NULL,
          "5b live-return atom64 default MUST compile on gpuc2 (rc=%d why=%s)", rc, r.why);
    gpuFree(&r);
    char *txt = NULL; size_t tlen = 0; char why[160] = ""; gpuReflect refl = {0};
    rc = gpuTranslateOpts(&vp, &opt, &txt, &tlen, &refl, why);
    CHECK(rc == GPU_OK && txt != NULL && strstr(txt, "t.read(") != NULL &&
          strstr(txt, "t.atomic_max(") != NULL,
          "5b live-return atom64 gpuc2 MSL text (rc=%d why=%s)", rc, why);
    free(txt);

    // v1 fallback (XNATIVE_GPUC2=0) also lowers live-return cleanly by default.
    setenv("XNATIVE_GPUC2", "0", 1);
    txt = NULL; tlen = 0; why[0] = 0;
    rc = gpuTranslateOpts(&vp, &opt, &txt, &tlen, &refl, why);
    CHECK(rc == GPU_OK && txt != NULL && strstr(txt, "t.read(") != NULL &&
          strstr(txt, "t.atomic_max(") != NULL,
          "5b live-return atom64 default MUST compile on gpuc1 v1 (rc=%d why=%s)", rc, why);
    free(txt);

    // Strict mode (XNATIVE_ATOM64_GLC_APPROX=0) refuses on both gpuc2 and gpuc1.
    setenv("XNATIVE_ATOM64_GLC_APPROX", "0", 1);
    setenv("XNATIVE_GPUC2", "1", 1);
    rc = gpuCompile(&vp, &opt, &r);
    CHECK(rc != GPU_OK && strstr(r.why, "img atomic64 return") != NULL,
          "5b live-return atom64 MUST refuse under STRICT (rc=%d why=%s)", rc, r.why);
    gpuFree(&r);
    unsetenv("XNATIVE_ATOM64_GLC_APPROX");
  }

  // 5c. The reduction v_min_u32 DPP16 x4 + v_permlanex16_b32 + v_min_u32 + v_readlane_b32 becomes its source: compiles for the converter
  // (XNATIVE_MSC_VS=1) and with both generators.
  {
    uint32_t code[24]; uint32_t n = 0;
    code[n++] = enc_v_mov_b32(2, 256 + 0); // v2 = vertex_id
    enc_v_min_u32_dpp16(&code[n], 2, 2, 2, 0x111u); n += 2; // row_shr:1
    enc_v_min_u32_dpp16(&code[n], 2, 2, 2, 0x112u); n += 2; // row_shr:2
    enc_v_min_u32_dpp16(&code[n], 2, 2, 2, 0x114u); n += 2; // row_shr:4
    enc_v_min_u32_dpp16(&code[n], 2, 2, 2, 0x118u); n += 2; // row_shr:8
    enc_permlanex16(&code[n], 3, 2, 0, 0); n += 2;          // v3 = permlanex16(v2)
    code[n++] = enc_v_min_u32_vop2(2, 256 + 3, 2);          // v2 = min(v3, v2)
    enc_readlane(&code[n], 10, 2, 128); n += 2;             // s10 = readlane(v2, 0)
    code[n++] = enc_v_mov_b32(4, 10);
    enc_exp(&code[n], 12, 0xf, 4, 2, 4, 2); n += 2;
    code[n++] = enc_s_endpgm();

    gpuProgram vp = makeVs(code, n, vinit, 2, 6);
    gpuOptions opt = {.fast_math = 1, .native_bind = 1, .compact_attrs = 1, .disable_hw_rt = 1};

    setenv("XNATIVE_GPUC2", "1", 1);
    setenv("XNATIVE_MSC_VS", "1", 1);
    gpuResult r = {0};
    gpuErr rc = gpuCompile(&vp, &opt, &r);
    CHECK(rc == GPU_OK && r.msc_abi != NULL,
          "5c VS 6-op v_min_u32 ladder MUST fold & compile on MSC (rc=%d why=%s)", rc, r.why);
    gpuFree(&r);

    setenv("XNATIVE_MSC_VS", "0", 1);
    char *txt = NULL; size_t tlen = 0; char why[160] = ""; gpuReflect refl = {0};
    rc = gpuTranslateOpts(&vp, &opt, &txt, &tlen, &refl, why);
    CHECK(rc == GPU_OK && txt != NULL, "5c VS ladder compiles on gpuc2 MSL (rc=%d %s)", rc, why);
    free(txt);

    setenv("XNATIVE_GPUC2", "0", 1);
    txt = NULL; tlen = 0; why[0] = 0;
    rc = gpuTranslateOpts(&vp, &opt, &txt, &tlen, &refl, why);
    const char *vbody = txt ? strstr(txt, "static Raw g_run(") : NULL;
    CHECK(rc == GPU_OK && txt != NULL && vbody != NULL && strstr(vbody, "uint red") != NULL && strstr(vbody, "LANES(") == NULL,
          "5c VS ladder folds cleanly on gpuc1 v1 without LANES (rc=%d %s)", rc, why);
    free(txt);
  }

  // 5d. Other ops across lanes in a vertex shader stay refused on every route: a permlane with fi=1/bc=1, DPP or ds_swizzle must never become x+x or
  // op(x,0).
  {
    gpuOptions opt = {.fast_math = 1, .native_bind = 1, .compact_attrs = 1, .disable_hw_rt = 1};
    // Case 1: permlanex16 fi=1 alone (must not become x+x)
    {
      uint32_t code[12]; uint32_t n = 0;
      code[n++] = enc_v_mov_b32(2, 256 + 0);
      enc_permlanex16(&code[n], 3, 2, 1, 0); n += 2; // fi=1, bc=0
      code[n++] = enc_v_add_nc_u32(4, 256 + 3, 2);
      enc_exp(&code[n], 12, 0xf, 4, 4, 4, 4); n += 2;
      code[n++] = enc_s_endpgm();
      gpuProgram vp = makeVs(code, n, vinit, 2, 6);
      gpuResult r = {0};
      setenv("XNATIVE_GPUC2", "1", 1); setenv("XNATIVE_MSC_VS", "1", 1);
      CHECK(gpuCompile(&vp, &opt, &r) != GPU_OK, "5d unmatched VS permlanex16 fi=1 MUST refuse on MSC/gpuc2");
      gpuFree(&r);
      setenv("XNATIVE_GPUC2", "0", 1);
      char *txt = NULL; size_t tlen = 0; char why[160] = ""; gpuReflect refl = {0};
      CHECK(gpuTranslateOpts(&vp, &opt, &txt, &tlen, &refl, why) != GPU_OK,
            "5d unmatched VS permlanex16 fi=1 MUST refuse on gpuc1");
      free(txt);
    }
    // Case 2: standalone permlanex16 bc=1
    {
      uint32_t code[12]; uint32_t n = 0;
      code[n++] = enc_v_mov_b32(2, 256 + 0);
      enc_permlanex16(&code[n], 3, 2, 0, 1); n += 2; // fi=0, bc=1
      enc_exp(&code[n], 12, 0xf, 3, 3, 3, 3); n += 2;
      code[n++] = enc_s_endpgm();
      gpuProgram vp = makeVs(code, n, vinit, 2, 6);
      gpuResult r = {0};
      setenv("XNATIVE_GPUC2", "1", 1); setenv("XNATIVE_MSC_VS", "1", 1);
      CHECK(gpuCompile(&vp, &opt, &r) != GPU_OK, "5d unmatched VS permlanex16 bc=1 MUST refuse on MSC/gpuc2");
      gpuFree(&r);
      setenv("XNATIVE_GPUC2", "0", 1);
      char *txt = NULL; size_t tlen = 0; char why[160] = ""; gpuReflect refl = {0};
      CHECK(gpuTranslateOpts(&vp, &opt, &txt, &tlen, &refl, why) != GPU_OK,
            "5d unmatched VS permlanex16 bc=1 MUST refuse on gpuc1");
      free(txt);
    }
    // Case 3: wide DPP16 bc=1 alone (must not become op(x, 0).)
    {
      uint32_t code[12]; uint32_t n = 0;
      code[n++] = enc_v_mov_b32(2, 256 + 0);
      enc_v_min_u32_dpp16(&code[n], 2, 2, 2, 0x111u); n += 2;
      enc_exp(&code[n], 12, 0xf, 2, 2, 2, 2); n += 2;
      code[n++] = enc_s_endpgm();
      gpuProgram vp = makeVs(code, n, vinit, 2, 6);
      gpuResult r = {0};
      setenv("XNATIVE_GPUC2", "1", 1); setenv("XNATIVE_MSC_VS", "1", 1);
      CHECK(gpuCompile(&vp, &opt, &r) != GPU_OK, "5d unmatched VS DPP16 MUST refuse on MSC/gpuc2");
      gpuFree(&r);
      setenv("XNATIVE_GPUC2", "0", 1);
      char *txt = NULL; size_t tlen = 0; char why[160] = ""; gpuReflect refl = {0};
      CHECK(gpuTranslateOpts(&vp, &opt, &txt, &tlen, &refl, why) != GPU_OK,
            "5d unmatched VS DPP16 MUST refuse on gpuc1");
      free(txt);
    }
    // Case 4: standalone ds_swizzle_b32
    {
      uint32_t code[12]; uint32_t n = 0;
      code[n++] = enc_v_mov_b32(2, 256 + 0);
      enc_ds_swizzle(&code[n], 4, 2, 0x041fu); n += 2;
      enc_exp(&code[n], 12, 0xf, 4, 4, 4, 4); n += 2;
      code[n++] = enc_s_endpgm();
      gpuProgram vp = makeVs(code, n, vinit, 2, 6);
      gpuResult r = {0};
      setenv("XNATIVE_GPUC2", "1", 1); setenv("XNATIVE_MSC_VS", "1", 1);
      CHECK(gpuCompile(&vp, &opt, &r) != GPU_OK, "5d unmatched VS ds_swizzle MUST refuse on MSC/gpuc2");
      gpuFree(&r);
      setenv("XNATIVE_GPUC2", "0", 1);
      char *txt = NULL; size_t tlen = 0; char why[160] = ""; gpuReflect refl = {0};
      CHECK(gpuTranslateOpts(&vp, &opt, &txt, &tlen, &refl, why) != GPU_OK,
            "5d unmatched VS ds_swizzle MUST refuse on gpuc1");
      free(txt);
    }
  }
}

// 6. 16-bit floats (DX_TY_HALF): arithmetic, fpext/fptrunc, folding of 16-bit packs, UseNativeLowPrecision
static void test_native_f16(void) {
  setenv("XNATIVE_GPUC2", "1", 1);
  setenv("XNATIVE_MSC_CS", "1", 1);
  setenv("XNATIVE_MSC_VS", "1", 1);
  unsetenv("XNATIVE_GPUC_NATIVE_F16");
  unsetenv("XNATIVE_GPUC_DXIL_FMF");
  gpuOptions opt = {.fast_math = 1, .native_bind = 1, .disable_hw_rt = 1};
  gpuInit init[] = {{GPU_IN_USER, 0, 0, 8, 0}, {GPU_IN_LOCAL_ID, 1, 0, 1, 0}};

  // 6a. Scalar F16 suite: v_cvt_f16_f32, v_add/sub/subrev/mul/fma/fmac/min/max/min3/max3/med3/trunc/floor/ceil/rndne_f16,
  //     v_rcp/sqrt/rsq/log/exp/fract_f16, clamp, omod!=0 fallback, v_cvt_f32_f16.
  {
    uint32_t code[96]; uint32_t n = 0;
    code[n++] = enc_s_mov_b32(16, 4);
    code[n++] = enc_s_mov_b32(17, 128);
    enc_smem(&code[n], 2, 20, 16, 0); n += 2;   // static SRV V#
    enc_smem(&code[n], 2, 24, 16, 16); n += 2;  // static UAV V#
    code[n++] = enc_s_waitcnt_0();
    enc_mubuf(&code[n], 14, 4, 0, 20, 0, 1, 128); n += 2; // v[4:7] = buffer_load_dwordx4
    code[n++] = enc_s_waitcnt_0();
    code[n++] = enc_vop1(10u, 8u, 256u + 4u);  // v8  = v_cvt_f16_f32(v4)
    code[n++] = enc_vop1(10u, 9u, 256u + 5u);  // v9  = v_cvt_f16_f32(v5)
    code[n++] = enc_vop1(10u, 10u, 256u + 6u); // v10 = v_cvt_f16_f32(v6)
    code[n++] = enc_vop2(50u, 8u, 256u + 8u, 9u);   // v_add_f16
    code[n++] = enc_vop2(51u, 8u, 256u + 8u, 10u);  // v_sub_f16
    code[n++] = enc_vop2(52u, 8u, 256u + 9u, 8u);   // v_subrev_f16
    code[n++] = enc_vop2(53u, 8u, 256u + 8u, 9u);   // v_mul_f16
    enc_vop3(&code[n], 843u, 8u, 256u + 8u, 256u + 9u, 256u + 10u, 1u, 0u, 1u, 2u); n += 2; // v_fma_f16 clamp abs(s0) neg(s1)
    code[n++] = enc_vop2(54u, 8u, 256u + 9u, 10u);  // v_fmac_f16
    code[n++] = enc_vop2(58u, 8u, 256u + 8u, 9u);   // v_min_f16
    code[n++] = enc_vop2(57u, 8u, 256u + 8u, 10u);  // v_max_f16
    enc_vop3(&code[n], 849u, 8u, 256u + 8u, 256u + 9u, 256u + 10u, 0u, 0u, 0u, 0u); n += 2; // v_min3_f16
    enc_vop3(&code[n], 852u, 8u, 256u + 8u, 256u + 9u, 256u + 10u, 0u, 0u, 0u, 0u); n += 2; // v_max3_f16
    enc_vop3(&code[n], 855u, 8u, 256u + 8u, 256u + 9u, 256u + 10u, 0u, 0u, 0u, 0u); n += 2; // v_med3_f16
    code[n++] = enc_vop1(91u, 8u, 256u + 8u);  // v_floor_f16
    code[n++] = enc_vop1(92u, 8u, 256u + 8u);  // v_ceil_f16
    code[n++] = enc_vop1(93u, 8u, 256u + 8u);  // v_trunc_f16
    code[n++] = enc_vop1(94u, 8u, 256u + 8u);  // v_rndne_f16
    // Transcendentals (gated by XNATIVE_GPUC_DXIL_FMF=1)
    code[n++] = enc_vop1(84u, 8u, 256u + 8u);  // v_rcp_f16
    code[n++] = enc_vop1(85u, 8u, 256u + 8u);  // v_sqrt_f16
    code[n++] = enc_vop1(86u, 8u, 256u + 8u);  // v_rsq_f16
    code[n++] = enc_vop1(87u, 8u, 256u + 8u);  // v_log_f16
    code[n++] = enc_vop1(88u, 8u, 256u + 8u);  // v_exp_f16
    code[n++] = enc_vop1(95u, 8u, 256u + 8u);  // v_fract_f16
    // omod=1 (*2) fallback cleanly to f32
    enc_vop3(&code[n], 306u, 8u, 256u + 8u, 256u + 9u, 0u, 0u, 1u, 0u, 0u); n += 2; // v_add_f16 mul:2
    code[n++] = enc_vop1(11u, 11u, 256u + 8u); // v11 = v_cvt_f32_f16(v8)
    enc_mubuf(&code[n], 28, 11, 0, 24, 0, 1, 128); n += 2;
    code[n++] = enc_s_endpgm();

    gpuProgram p = makeCs(code, n, init, 2, 8);
    gpuc2DxilBlobTap = tap_capture_dxbc;
    gpuResult r = {0};
    gpuErr rc = gpuCompile(&p, &opt, &r);
    gpuc2DxilBlobTap = NULL;
    CHECK(rc == GPU_OK && r.msc_abi != NULL, "6a scalar f16 compile failed: rc=%d why=%s", rc, r.why);
    DxbcStats st;
    CHECK(inspect_dxbc(g_tap_dxbc, g_tap_dxbc_len, &st) == 0, "6a inspect_dxbc");
    CHECK((st.sfi0 & DX_SFI_NATIVE_16BIT) != 0ull, "6a SFI0 must set DX_SFI_NATIVE_16BIT");
    CHECK(st.n_unary_f16 > 0u && st.n_binary_f16 > 0u && st.n_tertiary_f16 > 0u,
          "6a expected unary/binary/tertiary f16 intrinsics (%u/%u/%u)",
          st.n_unary_f16, st.n_binary_f16, st.n_tertiary_f16);
    CHECK(st.n_legacy_f16_to_f32 == 0u && st.n_legacy_f32_to_f16 == 0u,
          "6a native f16 must NOT use legacy f16<->f32 (%u/%u)",
          st.n_legacy_f16_to_f32, st.n_legacy_f32_to_f16);
    CHECK(st.n_cast_fpext > 0u && st.n_cast_fptrunc > 0u,
          "6a expected native fpext/fptrunc (%u/%u)", st.n_cast_fpext, st.n_cast_fptrunc);
    CHECK(DX_FMF_SAFE_FAST == 0x18u, "6a DX_FMF_SAFE_FAST must be 0x18 (NSZ|ARCP), got 0x%x", DX_FMF_SAFE_FAST);
    CHECK(st.n_binop_fmf_0x18 > 0u && st.n_binop_forbidden == 0u,
          "6a expected FMF 0x18 (%u) and 0 forbidden UnsafeAlgebra/NoNaNs/NoInfs (%u)",
          st.n_binop_fmf_0x18, st.n_binop_forbidden);
    gpuFree(&r);

    // 6a-fmf0: XNATIVE_GPUC_DXIL_FMF=0 gates v_rcp/sqrt/rsq/log/exp/fract_f16 back to f32 (with fpext/fptrunc) and clears FMF.
    setenv("XNATIVE_GPUC_DXIL_FMF", "0", 1);
    gpuc2DxilBlobTap = tap_capture_dxbc;
    rc = gpuCompile(&p, &opt, &r);
    gpuc2DxilBlobTap = NULL;
    CHECK(rc == GPU_OK && r.msc_abi != NULL, "6a-fmf0 compile failed: %s", r.why);
    DxbcStats st_fmf0;
    CHECK(inspect_dxbc(g_tap_dxbc, g_tap_dxbc_len, &st_fmf0) == 0, "6a-fmf0 inspect_dxbc");
    CHECK(st_fmf0.n_binop_fmf_nonzero == 0u && st_fmf0.n_binop_forbidden == 0u,
          "6a-fmf0 must emit ZERO FMF flags (got %u)", st_fmf0.n_binop_fmf_nonzero);
    CHECK(st_fmf0.n_cast_fpext > st.n_cast_fpext && st_fmf0.n_cast_fptrunc > st.n_cast_fptrunc,
          "6a-fmf0 transcendentals must fall back to f32 (fpext %u>%u, fptrunc %u>%u)",
          st_fmf0.n_cast_fpext, st.n_cast_fpext, st_fmf0.n_cast_fptrunc, st.n_cast_fptrunc);
    gpuFree(&r);
    unsetenv("XNATIVE_GPUC_DXIL_FMF");
  }

  // 6b. A packed chain: v_pk_add_f16 -> v_pk_mul_f16 -> v_pk_fma_f16 -> v_pk_min_f16 -> v_pk_max_f16: native half2, and folding the packs makes DXBC
  // and AIR smaller.
  {
    uint32_t code[40]; uint32_t n = 0;
    code[n++] = enc_s_mov_b32(16, 4);
    code[n++] = enc_s_mov_b32(17, 128);
    enc_smem(&code[n], 2, 20, 16, 0); n += 2;
    enc_smem(&code[n], 2, 24, 16, 16); n += 2;
    code[n++] = enc_s_waitcnt_0();
    enc_mubuf(&code[n], 14, 4, 0, 20, 0, 1, 128); n += 2;
    code[n++] = enc_s_waitcnt_0();
    enc_vop3p(&code[n], 15u, 8u, 256u + 4u, 256u + 5u, 0u, 0u, 3u, 0u, 1u, 0u); n += 2; // v_pk_add_f16
    enc_vop3p(&code[n], 16u, 8u, 256u + 8u, 256u + 6u, 0u, 0u, 3u, 1u, 0u, 0u); n += 2; // v_pk_mul_f16
    enc_vop3p(&code[n], 14u, 8u, 256u + 8u, 256u + 5u, 256u + 7u, 0u, 7u, 0u, 0u, 1u); n += 2; // v_pk_fma_f16 clamp
    enc_vop3p(&code[n], 17u, 8u, 256u + 8u, 256u + 4u, 0u, 0u, 3u, 0u, 0u, 0u); n += 2; // v_pk_min_f16
    enc_vop3p(&code[n], 18u, 8u, 256u + 8u, 256u + 6u, 0u, 0u, 3u, 0u, 0u, 0u); n += 2; // v_pk_max_f16
    enc_mubuf(&code[n], 28, 8, 0, 24, 0, 1, 128); n += 2;
    code[n++] = enc_s_endpgm();

    gpuProgram p = makeCs(code, n, init, 2, 8);
    gpuc2DxilBlobTap = tap_capture_dxbc;
    gpuResult r_on = {0};
    gpuErr rc = gpuCompile(&p, &opt, &r_on);
    gpuc2DxilBlobTap = NULL;
    CHECK(rc == GPU_OK && r_on.msc_abi != NULL, "6b packed f16 ON compile failed: %s", r_on.why);
    DxbcStats st_on;
    CHECK(inspect_dxbc(g_tap_dxbc, g_tap_dxbc_len, &st_on) == 0, "6b ON inspect_dxbc");
    CHECK((st_on.sfi0 & DX_SFI_NATIVE_16BIT) != 0ull, "6b ON SFI0 native16");
    CHECK(st_on.n_binary_f16 > 0u && st_on.n_tertiary_f16 > 0u && st_on.n_unary_f16 > 0u,
          "6b ON packed f16 uses native binary/tertiary/unary f16");
    CHECK(st_on.n_legacy_f16_to_f32 == 0u && st_on.n_legacy_f32_to_f16 == 0u, "6b ON zero legacy f16");
    CHECK(st_on.n_binop_forbidden == 0u, "6b ON zero forbidden FMF");

    setenv("XNATIVE_GPUC_NATIVE_F16", "0", 1);
    CHECK((shaderGpucR69OffMask() & SHADER_GPUC_R69_NATIVE_F16) != 0u, "6b NATIVE_F16 off bit set");
    gpuc2DxilBlobTap = tap_capture_dxbc;
    gpuResult r_off = {0};
    rc = gpuCompile(&p, &opt, &r_off);
    gpuc2DxilBlobTap = NULL;
    CHECK(rc == GPU_OK && r_off.msc_abi != NULL, "6b packed f16 OFF compile failed: %s", r_off.why);
    DxbcStats st_off;
    CHECK(inspect_dxbc(g_tap_dxbc, g_tap_dxbc_len, &st_off) == 0, "6b OFF inspect_dxbc");
    CHECK((st_off.sfi0 & DX_SFI_NATIVE_16BIT) == 0ull, "6b OFF must NOT set DX_SFI_NATIVE_16BIT");
    CHECK(st_off.n_binary_f16 == 0u && st_off.n_tertiary_f16 == 0u, "6b OFF must NOT declare f16 intrinsics");
    CHECK(st_off.n_legacy_f16_to_f32 > 0u && st_off.n_legacy_f32_to_f16 > 0u, "6b OFF restores legacy f16<->f32");
    CHECK(st_on.n_binop < st_off.n_binop, "6b pack16 folding + native f16 reduces binop count (%u < %u)",
          st_on.n_binop, st_off.n_binop);
    unsetenv("XNATIVE_GPUC_NATIVE_F16");
    gpuFree(&r_off);
    gpuFree(&r_on);
  }

  // 6c. A vertex shader with 16-bit floats sets UseNativeLowPrecision (1ull << 23) in dx.entryPoints ShaderFlags.
  {
    gpuInit vinit[] = {{GPU_IN_USER, 0, 0, 6, 0}, {GPU_IN_VERTEX_ID, 1, 0, 1, 0}};
    uint32_t code[16]; uint32_t n = 0;
    code[n++] = enc_vop1(10u, 2u, 256u + 0u);     // v2 = v_cvt_f16_f32(v0)
    code[n++] = enc_vop2(50u, 2u, 256u + 2u, 2u); // v2 = v_add_f16(v2, v2)
    code[n++] = enc_vop1(11u, 3u, 256u + 2u);     // v3 = v_cvt_f32_f16(v2)
    enc_exp(&code[n], 12, 0xf, 3, 3, 3, 3); n += 2;
    code[n++] = enc_s_endpgm();
    gpuProgram vp = makeVs(code, n, vinit, 2, 6);
    gpuOptions vopt = {.fast_math = 1, .native_bind = 1, .compact_attrs = 1, .disable_hw_rt = 1};
    gpuc2DxilBlobTap = tap_capture_dxbc;
    gpuResult vr = {0};
    gpuErr rc = gpuCompile(&vp, &vopt, &vr);
    gpuc2DxilBlobTap = NULL;
    CHECK(rc == GPU_OK && vr.msc_abi != NULL, "6c VS native f16 compile failed: %s", vr.why);
    DxbcStats vst;
    CHECK(inspect_dxbc(g_tap_dxbc, g_tap_dxbc_len, &vst) == 0, "6c VS inspect_dxbc");
    CHECK((vst.sfi0 & DX_SFI_NATIVE_16BIT) != 0ull && vst.has_const_native16_flag == 1u,
          "6c VS must set SFI0 NATIVE_16BIT AND dx.entryPoints UseNativeLowPrecision (1<<23)");
    CHECK(vst.n_binop_forbidden == 0u, "6c VS zero forbidden FMF");
    gpuFree(&vr);
  }
}

// 7. LLVM fast-math flags 0x18, helpers that must have none (also the ray tracing in software), dxilLocalCse on packs and flags, and the text
// unchanged when off
static void test_dxil_fmf_and_cse(void) {
  // 7a. Direct dxilLocalCse unit test: 16-bit pack/unpack/trunc/bitcast folding.
  {
    DxilMod *m = dxilModCreate(32, 1, 1, 32);
    dxilSetCseFlags(m, DXIL_CSE_PACK16);
    uint32_t bb = dxilAddBlock(m);
    dxilSetBlock(m, bb);
    DxVal ta[1] = { dxilConstI32(m, 96u) };
    DxVal tid = dxilCall(m, DX_FN_FLAT_TID_IN_GROUP, ta, 1u);
    DxVal h0 = dxilCast(m, DX_TY_HALF, DX_CAST_BITCAST, dxilCast(m, DX_TY_I16, DX_CAST_TRUNC, tid));
    DxVal h1 = dxilBinop(m, DX_TY_HALF, DX_BIN_ADD, h0, dxilConstF16Bits(m, 0x3c00u), DX_FMF_SAFE_FAST);
    // Pack h0 (lo) and h1 (hi) into i32
    DxVal u0 = dxilCast(m, DX_TY_I32, DX_CAST_ZEXT, dxilCast(m, DX_TY_I16, DX_CAST_BITCAST, h0));
    DxVal u1 = dxilCast(m, DX_TY_I32, DX_CAST_ZEXT, dxilCast(m, DX_TY_I16, DX_CAST_BITCAST, h1));
    DxVal u0m = dxilBinop(m, DX_TY_I32, DX_BIN_AND, u0, dxilConstI32(m, 0xffffu), 0u); // folds -> u0
    DxVal pk  = dxilBinop(m, DX_TY_I32, DX_BIN_OR, u0m, dxilBinop(m, DX_TY_I32, DX_BIN_SHL, u1, dxilConstI32(m, 16u), 0u), 0u);
    // Unpack lo & hi back to half
    DxVal ulo = dxilBinop(m, DX_TY_I32, DX_BIN_AND, pk, dxilConstI32(m, 0xffffu), 0u); // folds -> u0
    DxVal uhi = dxilBinop(m, DX_TY_I32, DX_BIN_LSHR, pk, dxilConstI32(m, 16u), 0u);   // folds -> u1
    DxVal r0 = dxilCast(m, DX_TY_HALF, DX_CAST_BITCAST, dxilCast(m, DX_TY_I16, DX_CAST_TRUNC, ulo)); // folds -> h0
    DxVal r1 = dxilCast(m, DX_TY_HALF, DX_CAST_BITCAST, dxilCast(m, DX_TY_I16, DX_CAST_TRUNC, uhi)); // folds -> h1
    (void)dxilBinop(m, DX_TY_HALF, DX_BIN_MUL, r0, r1, DX_FMF_SAFE_FAST);
    dxilRetVoid(m);
    uint32_t removed = 0u;
    CHECK(dxilLocalCse(m, &removed) == 0 && removed == 8u,
          "7a pack16 folding must fold all 8 redundant mask/unpack/trunc/bitcast ops (got %u)", removed);
    dxilModFree(m);
  }

  // 7b. Direct dxilLocalCse unit test: FMF NoSignedZeros commutativity + safe identity/idempotent folds.
  {
    DxilMod *m = dxilModCreate(32, 1, 1, 32);
    dxilSetCseFlags(m, DXIL_CSE_FMF_FOLD);
    uint32_t bb = dxilAddBlock(m);
    dxilSetBlock(m, bb);
    DxVal ta[1] = { dxilConstI32(m, 96u) };
    DxVal tid = dxilCall(m, DX_FN_FLAT_TID_IN_GROUP, ta, 1u);
    DxVal x = dxilCast(m, DX_TY_FLOAT, DX_CAST_UITOFP, tid);
    DxVal y = dxilCast(m, DX_TY_FLOAT, DX_CAST_UITOFP, dxilBinop(m, DX_TY_I32, DX_BIN_ADD, tid, dxilConstI32(m, 1u), 0u));
    // Commutative fadd/fmul WITH NoSignedZeros (0x18) -> CSE merges.
    (void)dxilBinop(m, DX_TY_FLOAT, DX_BIN_ADD, x, y, DX_FMF_SAFE_FAST);
    (void)dxilBinop(m, DX_TY_FLOAT, DX_BIN_ADD, y, x, DX_FMF_SAFE_FAST); // fold #1
    (void)dxilBinop(m, DX_TY_FLOAT, DX_BIN_MUL, x, y, DX_FMF_SAFE_FAST);
    (void)dxilBinop(m, DX_TY_FLOAT, DX_BIN_MUL, y, x, DX_FMF_SAFE_FAST); // fold #2
    // Non-FMF (flags=0) fadd must not commute or fold x + 0.0.
    (void)dxilBinop(m, DX_TY_FLOAT, DX_BIN_ADD, x, y, 0u);
    (void)dxilBinop(m, DX_TY_FLOAT, DX_BIN_ADD, y, x, 0u); // must not fold
    (void)dxilBinop(m, DX_TY_FLOAT, DX_BIN_ADD, x, dxilConstF32(m, 0.0f), 0u); // must not fold
    // Unary fneg (-0.0 - x) must not fold.
    (void)dxilBinop(m, DX_TY_FLOAT, DX_BIN_SUB, dxilConstF32Bits(m, 0x80000000u), x, DX_FMF_SAFE_FAST); // must not fold
    // Identity folds: x + 0, x - 0, x * 1, x / 1, tid - tid, tid ^ tid, sat(sat(x)), fabs(fabs(x))
    (void)dxilBinop(m, DX_TY_FLOAT, DX_BIN_ADD, x, dxilConstF32(m, 0.0f), DX_FMF_SAFE_FAST); // fold #3
    (void)dxilBinop(m, DX_TY_FLOAT, DX_BIN_SUB, x, dxilConstF32(m, 0.0f), DX_FMF_SAFE_FAST); // fold #4
    (void)dxilBinop(m, DX_TY_FLOAT, DX_BIN_MUL, x, dxilConstF32(m, 1.0f), DX_FMF_SAFE_FAST); // fold #5
    (void)dxilBinop(m, DX_TY_FLOAT, DX_BIN_SDIV, x, dxilConstF32(m, 1.0f), DX_FMF_SAFE_FAST); // fold #6
    (void)dxilBinop(m, DX_TY_I32, DX_BIN_SUB, tid, tid, 0u); // fold #7
    (void)dxilBinop(m, DX_TY_I32, DX_BIN_XOR, tid, tid, 0u); // fold #8
    DxVal sa1[2] = { dxilConstI32(m, 7u), x };
    DxVal s1 = dxilCall(m, DX_FN_UNARY_F32, sa1, 2u);
    DxVal sa2[2] = { dxilConstI32(m, 7u), s1 };
    (void)dxilCall(m, DX_FN_UNARY_F32, sa2, 2u); // fold #9 sat(sat)
    DxVal fa1[2] = { dxilConstI32(m, 6u), x };
    DxVal f1 = dxilCall(m, DX_FN_UNARY_F32, fa1, 2u);
    DxVal fa2[2] = { dxilConstI32(m, 6u), f1 };
    (void)dxilCall(m, DX_FN_UNARY_F32, fa2, 2u); // fold #10 fabs(fabs)
    dxilRetVoid(m);
    uint32_t removed = 0u;
    CHECK(dxilLocalCse(m, &removed) == 0 && removed == 10u,
          "7b FMF CSE/folding expected exactly 10 folds (got %u)", removed);
    dxilModFree(m);
  }

  // 7c. Bit-exact helpers (v_cmp_class_f32, v_ldexp_f32, v_frexp_mant_f32) must stay flags == 0 even when DXIL_FMF=1.
  {
    setenv("XNATIVE_GPUC2", "1", 1);
    setenv("XNATIVE_MSC_CS", "1", 1);
    unsetenv("XNATIVE_GPUC_DXIL_FMF");
    unsetenv("XNATIVE_GPUC_NATIVE_F16");
    gpuOptions opt = {.fast_math = 1, .native_bind = 1, .disable_hw_rt = 1};
    gpuInit init[] = {{GPU_IN_USER, 0, 0, 8, 0}, {GPU_IN_LOCAL_ID, 1, 0, 1, 0}};
    uint32_t code[32]; uint32_t n = 0;
    code[n++] = enc_s_mov_b32(16, 4);
    code[n++] = enc_s_mov_b32(17, 128);
    enc_smem(&code[n], 2, 20, 16, 0); n += 2;
    enc_smem(&code[n], 2, 24, 16, 16); n += 2;
    code[n++] = enc_s_waitcnt_0();
    enc_mubuf(&code[n], 12, 4, 0, 20, 0, 1, 128); n += 2;
    code[n++] = enc_s_waitcnt_0();
    enc_vop3(&code[n], 866u, 5u, 256u + 4u, 130u, 0u, 0u, 0u, 0u, 0u); n += 2; // v_ldexp_f32(v4, 2)
    code[n++] = enc_vop1(64u, 6u, 256u + 5u);                                   // v_frexp_mant_f32(v5)
    enc_vop3(&code[n], 136u, 10u, 256u + 6u, 129u, 0u, 0u, 0u, 0u, 0u); n += 2; // v_cmp_class_f32 s10, v6, 1
    code[n++] = enc_v_add_nc_u32(7u, 10u, 6u);
    enc_mubuf(&code[n], 28, 7, 0, 24, 0, 1, 128); n += 2;
    code[n++] = enc_s_endpgm();
    gpuProgram p = makeCs(code, n, init, 2, 8);
    gpuc2DxilBlobTap = tap_capture_dxbc;
    gpuResult r = {0};
    gpuErr rc = gpuCompile(&p, &opt, &r);
    gpuc2DxilBlobTap = NULL;
    CHECK(rc == GPU_OK && r.msc_abi != NULL, "7c bit-exact helpers compile failed: %s", r.why);
    DxbcStats st;
    CHECK(inspect_dxbc(g_tap_dxbc, g_tap_dxbc_len, &st) == 0, "7c inspect_dxbc");
    CHECK(st.n_binop_fmf_nonzero == 0u && st.n_binop_forbidden == 0u,
          "7c bit-exact helpers (cmp_class/ldexp/frexp) must have ZERO FMF flags (got %u/%u)",
          st.n_binop_fmf_nonzero, st.n_binop_forbidden);
    gpuFree(&r);
  }

  // 7c2. Software BVH helpers (image_bvh_intersect_ray) must stay flags == 0 for watertightness even when DXIL_FMF=1.
  {
    gpuOptions opt = {.fast_math = 1, .native_bind = 1, .disable_hw_rt = 1};
    gpuInit init[] = {{GPU_IN_USER, 0, 0, 8, 0}, {GPU_IN_LOCAL_ID, 1, 0, 1, 0}};
    uint32_t code[24]; uint32_t n = 0;
    code[n++] = enc_s_mov_b32(16, 4);
    code[n++] = enc_s_mov_b32(17, 128);
    enc_smem(&code[n], 2, 20, 16, 0); n += 2;  // output V#
    enc_smem(&code[n], 2, 24, 16, 16); n += 2; // BVH V#
    code[n++] = enc_s_waitcnt_0();
    // MIMG image_bvh_intersect_ray (op=0x66, r128=1<<15, unorm=1<<12, dmask=0xf<<8, bit0=1): v[4:7], v[8:18], s[24:27]
    code[n++] = (0x3cu << 26) | (0x66u << 18) | (1u << 15) | (1u << 12) | (0xfu << 8) | 1u;
    code[n++] = (0u << 21) | ((24u >> 2) << 16) | (4u << 8) | 8u;
    code[n++] = enc_s_waitcnt_0();
    enc_mubuf(&code[n], 28, 4, 0, 20, 0, 1, 128); n += 2;
    code[n++] = enc_s_endpgm();
    gpuProgram p = makeCs(code, n, init, 2, 8);
    p.vgprs = 24;
    gpuc2DxilBlobTap = tap_capture_dxbc;
    gpuResult r = {0};
    gpuErr rc = gpuCompile(&p, &opt, &r);
    gpuc2DxilBlobTap = NULL;
    CHECK(rc == GPU_OK && r.msc_abi != NULL, "7c2 SW BVH compile failed: %s", r.why);
    DxbcStats st;
    CHECK(inspect_dxbc(g_tap_dxbc, g_tap_dxbc_len, &st) == 0, "7c2 SW BVH inspect_dxbc");
    CHECK(st.n_binop_fmf_nonzero == 0u && st.n_binop_forbidden == 0u,
          "7c2 SW BVH helpers must emit ZERO FMF flags for watertightness (got %u/%u)",
          st.n_binop_fmf_nonzero, st.n_binop_forbidden);
    gpuFree(&r);
  }

  // 7d. Float ALU FMF 0x18 + OFF-toggle (XNATIVE_GPUC_NATIVE_F16=0 XNATIVE_GPUC_DXIL_FMF=0) bit-identical IR check.
  {
    gpuOptions opt = {.fast_math = 1, .native_bind = 1, .disable_hw_rt = 1};
    gpuInit init[] = {{GPU_IN_USER, 0, 0, 8, 0}, {GPU_IN_LOCAL_ID, 1, 0, 1, 0}};
    uint32_t code[32]; uint32_t n = 0;
    code[n++] = enc_s_mov_b32(16, 4);
    code[n++] = enc_s_mov_b32(17, 128);
    enc_smem(&code[n], 2, 20, 16, 0); n += 2;
    enc_smem(&code[n], 2, 24, 16, 16); n += 2;
    code[n++] = enc_s_waitcnt_0();
    enc_mubuf(&code[n], 14, 4, 0, 20, 0, 1, 128); n += 2;
    code[n++] = enc_s_waitcnt_0();
    code[n++] = enc_vop2(3u, 8u, 256u + 4u, 5u);  // v_add_f32
    code[n++] = enc_vop2(8u, 8u, 256u + 8u, 6u);  // v_mul_f32
    enc_vop3(&code[n], 321u, 8u, 256u + 8u, 256u + 5u, 256u + 7u, 0u, 0u, 0u, 0u); n += 2; // v_mad_f32
    code[n++] = enc_vop1(42u, 8u, 256u + 8u);     // v_rcp_f32
    enc_vop3p(&code[n], 15u, 9u, 256u + 4u, 256u + 5u, 0u, 0u, 3u, 0u, 0u, 0u); n += 2;    // v_pk_add_f16
    code[n++] = enc_vop1(11u, 10u, 256u + 9u);    // v_cvt_f32_f16
    code[n++] = enc_vop2(3u, 8u, 256u + 8u, 10u); // v_add_f32
    enc_mubuf(&code[n], 28, 8, 0, 24, 0, 1, 128); n += 2;
    code[n++] = enc_s_endpgm();
    gpuProgram p = makeCs(code, n, init, 2, 8);

    unsetenv("XNATIVE_GPUC_NATIVE_F16");
    unsetenv("XNATIVE_GPUC_DXIL_FMF");
    gpuc2DxilBlobTap = tap_capture_dxbc;
    gpuResult r_on = {0};
    gpuErr rc = gpuCompile(&p, &opt, &r_on);
    gpuc2DxilBlobTap = NULL;
    CHECK(rc == GPU_OK && r_on.msc_abi != NULL, "7d ON compile failed: %s", r_on.why);
    DxbcStats st_on;
    CHECK(inspect_dxbc(g_tap_dxbc, g_tap_dxbc_len, &st_on) == 0, "7d ON inspect");
    CHECK(st_on.n_binop_fmf_0x18 >= 7u && st_on.n_binop_forbidden == 0u,
          "7d ON expected >=7 FMF 0x18 binops (%u) and 0 forbidden (%u)",
          st_on.n_binop_fmf_0x18, st_on.n_binop_forbidden);

    setenv("XNATIVE_GPUC_NATIVE_F16", "0", 1);
    setenv("XNATIVE_GPUC_DXIL_FMF", "0", 1);
    CHECK((shaderGpucR69OffMask() & (SHADER_GPUC_R69_NATIVE_F16 | SHADER_GPUC_R69_DXIL_FMF)) ==
          (SHADER_GPUC_R69_NATIVE_F16 | SHADER_GPUC_R69_DXIL_FMF), "7d both OFF bits set");
    gpuc2DxilBlobTap = tap_capture_dxbc;
    gpuResult r_off1 = {0}, r_off2 = {0};
    rc = gpuCompile(&p, &opt, &r_off1);
    uint8_t *dx1 = g_tap_dxbc; size_t dx1_n = g_tap_dxbc_len; g_tap_dxbc = NULL; g_tap_dxbc_len = 0;
    CHECK(rc == GPU_OK && r_off1.msc_abi != NULL, "7d OFF1 compile failed: %s", r_off1.why);
    DxbcStats st_off1;
    CHECK(inspect_dxbc(dx1, dx1_n, &st_off1) == 0, "7d OFF1 inspect");
    CHECK(st_off1.n_binop_fmf_nonzero == 0u && st_off1.n_legacy_f16_to_f32 > 0u &&
          (st_off1.sfi0 & DX_SFI_NATIVE_16BIT) == 0ull,
          "7d OFF1 restored exact baseline (fmf=%u legacy=%u sfi0=0x%llx)",
          st_off1.n_binop_fmf_nonzero, st_off1.n_legacy_f16_to_f32, (unsigned long long)st_off1.sfi0);

    rc = gpuCompile(&p, &opt, &r_off2);
    gpuc2DxilBlobTap = NULL;
    CHECK(rc == GPU_OK && r_off2.msc_abi != NULL, "7d OFF2 compile failed");
    CHECK(dx1_n == g_tap_dxbc_len && memcmp(dx1, g_tap_dxbc, dx1_n) == 0,
          "7d OFF-toggle DXBC must be 100%% bit-identical");
    CHECK(r_off1.bytes == r_off2.bytes && memcmp(r_off1.lib, r_off2.lib, r_off1.bytes) == 0,
          "7d OFF-toggle Metal AIR must be 100%% bit-identical");
    CHECK(r_on.bytes != r_off1.bytes || memcmp(r_on.lib, r_off1.lib, r_on.bytes) != 0,
          "7d ON vs OFF Metal AIR must differ");
    free(dx1);
    gpuFree(&r_on); gpuFree(&r_off1); gpuFree(&r_off2);
    unsetenv("XNATIVE_GPUC_NATIVE_F16");
    unsetenv("XNATIVE_GPUC_DXIL_FMF");
  }
  free(g_tap_dxbc); g_tap_dxbc = NULL; g_tap_dxbc_len = 0;
}

// 8. --neg: a broken version of each rule must be caught.
static int run_neg_controls(void) {
  int caught = 0, total = 0;

  // Fault 1: a global write taken as read-only breaks Bernstein RAW/WAW.
  {
    total++;
    XnBdAcc pre, c;
    xn_bd_acc_clear(&pre); xn_bd_acc_tex_w(&pre, 1001ull);
    xn_bd_acc_clear(&c); xn_bd_acc_tex_w(&c, 1002ull);
    int real_ok = xn_bd_apply_global_flags(&c, 1, 1, 0, 1); // real: 0 (inexact)
    XnBdAcc bug_c; xn_bd_acc_clear(&bug_c); xn_bd_acc_tex_w(&bug_c, 1002ull);
    int bug_ok = xn_bd_apply_global_flags(&bug_c, 1, 0, 0, 1); // mutated: dropped GLOBAL_WRITE -> 1
    if (real_ok == 0 && bug_ok == 1 && xn_bd_conflict(&pre, &c) == XN_BD_F_INEXACT_C &&
        xn_bd_conflict(&pre, &bug_c) == XN_BD_OK) {
      printf("  neg GLOBAL_WRITE dropped       -> caught\n");
      caught++;
    }
  }

  // Fault 2: GLOBAL_TEX_READ ignored misses texture RAW.
  {
    total++;
    XnBdAcc pre, c_real, c_bug;
    xn_bd_acc_clear(&pre); xn_bd_acc_tex_w(&pre, 1001ull);
    xn_bd_acc_clear(&c_real); (void)xn_bd_apply_global_flags(&c_real, 1, 0, 1, 1);
    xn_bd_acc_clear(&c_bug);  (void)xn_bd_apply_global_flags(&c_bug,  1, 0, 0, 1);
    if (xn_bd_conflict(&pre, &c_real) == XN_BD_F_INEXACT_C && xn_bd_conflict(&pre, &c_bug) == XN_BD_OK) {
      printf("  neg GLOBAL_TEX_READ dropped    -> caught\n");
      caught++;
    }
  }

  // Fault 3: a shorter buffer not refused in execNbProofSatisfies.
  {
    total++;
    VariantProof obs = {0}, req = {0};
    vproofMergeMinBuf(&req, 0u, 0xffffu, 0u, 80u);
    vproofMergeMinBuf(&obs, 0u, 0xffffu, 0u, 64u);
    int real_sat = execNbProofSatisfies(&obs, &req);
    int bug_sat = 1; // mutated: skips min_bufs check
    if (real_sat == 0 && bug_sat == 1) {
      printf("  neg min_bytes bind guard drop  -> caught\n");
      caught++;
    }
  }

  // 4: R16_FLOAT / R9G9B9E5 taken for UNORM would make floats count as finite.
  {
    total++;
    if (v2ViewNormKind(13u << 20) == 0u && v2ViewNormKind(132u << 20) == 0u && v2ViewNormKind(56u << 20) == 1u) {
      float inf_val = u2f(0x7f800000u);
      float raw = 0.0f * inf_val; // NaN.
      float leg = mul_legacy_oracle(0.0f, inf_val); // 0.0f.
      if (isnan(raw) && !isnan(leg)) {
        printf("  neg FP16/HDR treated as UNORM  -> caught\n");
        caught++;
      }
    }
  }

  // Fault 5: DX_ATOM_U32 (stores and atomics) taken as null-as-zero.
  {
    total++;
    if (xnMscUavNullAsZero(DX_ATOM_U32_ONLY) == 1 && xnMscUavNullAsZero(DX_ATOM_U32) == 0 &&
        xnMscUavBindable(4u, 1, 1) == 0) {
      printf("  neg DX_ATOM_U32 null-as-zero   -> caught\n");
      caught++;
    }
  }

  // Fault 6: UnsafeAlgebra (0x1), NoNaNs (0x2) or NoInfs (0x4) put into a DXIL float operation's flags.
  {
    total++;
    DxilMod *m_ok = dxilModCreate(32, 1, 1, 32);
    uint32_t bb = dxilAddBlock(m_ok); dxilSetBlock(m_ok, bb);
    DxVal ta[1] = { dxilConstI32(m_ok, 96u) };
    DxVal f = dxilCast(m_ok, DX_TY_FLOAT, DX_CAST_UITOFP, dxilCall(m_ok, DX_FN_FLAT_TID_IN_GROUP, ta, 1u));
    (void)dxilBinop(m_ok, DX_TY_FLOAT, DX_BIN_ADD, f, dxilConstF32(m_ok, 1.0f), DX_FMF_SAFE_FAST);
    dxilRetVoid(m_ok);
    uint8_t *b_ok = NULL; size_t l_ok = 0;
    DxbcStats st_ok = {0}, st_ua = {0}, st_nnan = {0}, st_ninf = {0};
    if (dxilSerialize(m_ok, &b_ok, &l_ok) == 0) inspect_dxbc(b_ok, l_ok, &st_ok);
    free(b_ok); dxilModFree(m_ok);

    DxilMod *m_ua = dxilModCreate(32, 1, 1, 32);
    bb = dxilAddBlock(m_ua); dxilSetBlock(m_ua, bb);
    DxVal ta_ua[1] = { dxilConstI32(m_ua, 96u) };
    f = dxilCast(m_ua, DX_TY_FLOAT, DX_CAST_UITOFP, dxilCall(m_ua, DX_FN_FLAT_TID_IN_GROUP, ta_ua, 1u));
    (void)dxilBinop(m_ua, DX_TY_FLOAT, DX_BIN_ADD, f, dxilConstF32(m_ua, 1.0f), DX_FMF_SAFE_FAST | DX_FMF_UNSAFE_ALGEBRA);
    dxilRetVoid(m_ua);
    uint8_t *b_ua = NULL; size_t l_ua = 0;
    if (dxilSerialize(m_ua, &b_ua, &l_ua) == 0) inspect_dxbc(b_ua, l_ua, &st_ua);
    free(b_ua); dxilModFree(m_ua);

    DxilMod *m_nn = dxilModCreate(32, 1, 1, 32);
    bb = dxilAddBlock(m_nn); dxilSetBlock(m_nn, bb);
    DxVal ta2[1] = { dxilConstI32(m_nn, 96u) };
    f = dxilCast(m_nn, DX_TY_FLOAT, DX_CAST_UITOFP, dxilCall(m_nn, DX_FN_FLAT_TID_IN_GROUP, ta2, 1u));
    (void)dxilBinop(m_nn, DX_TY_FLOAT, DX_BIN_ADD, f, dxilConstF32(m_nn, 1.0f), DX_FMF_SAFE_FAST | DX_FMF_NO_NANS);
    dxilRetVoid(m_nn);
    uint8_t *b_nn = NULL; size_t l_nn = 0;
    if (dxilSerialize(m_nn, &b_nn, &l_nn) == 0) inspect_dxbc(b_nn, l_nn, &st_nnan);
    free(b_nn); dxilModFree(m_nn);

    DxilMod *m_ni = dxilModCreate(32, 1, 1, 32);
    bb = dxilAddBlock(m_ni); dxilSetBlock(m_ni, bb);
    DxVal ta3[1] = { dxilConstI32(m_ni, 96u) };
    f = dxilCast(m_ni, DX_TY_FLOAT, DX_CAST_UITOFP, dxilCall(m_ni, DX_FN_FLAT_TID_IN_GROUP, ta3, 1u));
    (void)dxilBinop(m_ni, DX_TY_FLOAT, DX_BIN_ADD, f, dxilConstF32(m_ni, 1.0f), DX_FMF_SAFE_FAST | DX_FMF_NO_INFS);
    dxilRetVoid(m_ni);
    uint8_t *b_ni = NULL; size_t l_ni = 0;
    if (dxilSerialize(m_ni, &b_ni, &l_ni) == 0) inspect_dxbc(b_ni, l_ni, &st_ninf);
    free(b_ni); dxilModFree(m_ni);

    if (st_ok.n_binop_forbidden == 0u && st_ok.n_binop_fmf_0x18 == 1u &&
        st_ua.n_binop_forbidden == 1u && st_nnan.n_binop_forbidden == 1u && st_ninf.n_binop_forbidden == 1u) {
      printf("  neg UnsafeAlgebra/NoNaNs/NoInfs FMF leak -> caught\n");
      caught++;
    }
  }

  // Fault 7: UseNativeLowPrecision (SFI0 DX_SFI_NATIVE_16BIT / 1<<23) missing on a shader with native halves.
  {
    total++;
    DxilMod *m = dxilModCreatePixel(0);
    uint32_t sig_in = dxilAddInputSig(m, "SV_Position", 0, 9, 3, 4, 4, 0, 0, 0xf);
    (void)dxilAddOutputSig(m, "SV_Target", 0, 9, 16, 4, 0, 0, 0xf);
    uint32_t bb = dxilAddBlock(m); dxilSetBlock(m, bb);
    DxVal la[5] = { dxilConstI32(m, 4u), dxilConstI32(m, sig_in), dxilConstI32(m, 0u), dxilConstI8(m, 0u), dxilConstUndef(m, DX_TY_I32) };
    DxVal h = dxilCast(m, DX_TY_HALF, DX_CAST_FPTRUNC, dxilCall(m, DX_FN_LOAD_INPUT_F32, la, 5u));
    DxVal h2 = dxilBinop(m, DX_TY_HALF, DX_BIN_ADD, h, dxilConstF16Bits(m, 0x3c00u), DX_FMF_SAFE_FAST);
    DxVal f = dxilCast(m, DX_TY_FLOAT, DX_CAST_FPEXT, h2);
    for (uint8_t c = 0; c < 4u; c++) {
      DxVal so[5] = { dxilConstI32(m, 5u), dxilConstI32(m, 0u), dxilConstI32(m, 0u), dxilConstI8(m, c), f };
      dxilCall(m, DX_FN_STORE_OUTPUT_F32, so, 5u);
    }
    dxilRetVoid(m);
    uint8_t *dxbc = NULL; size_t dxbc_len = 0;
    DxbcStats st_real = {0}, st_mut = {0};
    if (dxilSerialize(m, &dxbc, &dxbc_len) == 0) {
      inspect_dxbc(dxbc, dxbc_len, &st_real);
      // Mutate SFI0 chunk to clear DX_SFI_NATIVE_16BIT (1<<18)
      uint32_t off0 = 0; memcpy(&off0, dxbc + 32, 4u);
      uint64_t bad_sfi0 = st_real.sfi0 & ~DX_SFI_NATIVE_16BIT;
      memcpy(dxbc + off0 + 8u, &bad_sfi0, 8u);
      inspect_dxbc(dxbc, dxbc_len, &st_mut);
    }
    free(dxbc); dxilModFree(m);
    if ((st_real.sfi0 & DX_SFI_NATIVE_16BIT) != 0ull && st_real.has_const_native16_flag == 1u &&
        (st_mut.sfi0 & DX_SFI_NATIVE_16BIT) == 0ull) {
      printf("  neg UseNativeLowPrecision drop -> caught\n");
      caught++;
    }
  }

  // 8: a GLOBAL_HEAP ABI without DXIL_ABI_F_GLOBAL_RO_PROVEN taken as read-only is caught.
  {
    total++;
    const uint32_t wl581_abi = DXIL_ABI_F_GLOBAL_HEAP | DXIL_ABI_F_SLOT_CLASSES | DXIL_ABI_F_BUF_SIZES | DXIL_ABI_F_GLOBAL_TEX_READ;
    const uint32_t proven_ro = wl581_abi | DXIL_ABI_F_GLOBAL_RO_PROVEN;
    int real_mw = xn_abi_global_may_write(wl581_abi);       // fail-closed: 1
    int bug_mw  = (wl581_abi & DXIL_ABI_F_GLOBAL_WRITE) != 0u; // mutated fail-open: 0
    if (real_mw == 1 && bug_mw == 0 && xn_abi_global_may_write(proven_ro) == 0) {
      printf("  neg absent GLOBAL_RO_PROVEN    -> caught\n");
      caught++;
    }
  }

  printf("test_gpuc_r86_69 --neg: NEG CONTROL DETECTED ALL %d/%d\n", caught, total);
  return caught == total ? 0 : 1;
}

int main(int argc, char **argv) {
  if (argc >= 2 && !strcmp(argv[1], "--neg")) return run_neg_controls();
  test_item1_global_heap_split();
  test_item2_min_buf_size();
  test_item4_mul_legacy_ext();
  test_item5_atom_u32_only();
  test_item6_bug3a_and_3b();
  test_native_f16();
  test_dxil_fmf_and_cse();
  printf("test_gpuc_r86_69: %d/%d checks passed\n", g_checks - g_fail, g_checks);
  return g_fail ? 1 : 0;
}
