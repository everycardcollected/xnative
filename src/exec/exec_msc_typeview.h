// exec_msc_typeview.h: helpers for binding MSC shaders and for the legacy fallback in exec_metal.m. Pure C, no Metal, no allocation;
// tested by tests/unit/test_exec_msc_typeview.c.
// An MSC shader declares each SRV's dimension. A guest view row may carry another,
// view-compatible MTLTextureType for the same texels, because RDNA T#s are typeless. xnMscTypeViewPlan says whether a view of the wanted
// type over the bound texture is legal under Metal's view rules and reads the same texels at element 0, and which slices to take; if not,
// the draw / dispatch falls back to the legacy pipeline (reason 7).
// Also the view-row descriptor decode (xnLsUavDesc) and the gpuEnv.tag slot field (xnEnvTag: the ticket's slot a legacy shader marks
// beside the global UAV bitset).
#ifndef XNATIVE_EXEC_MSC_TYPEVIEW_H
#define XNATIVE_EXEC_MSC_TYPEVIEW_H

#include <stdint.h>

// What a row's type view is made from. A row of a texture made by level shows only some of the levels its storage has, and a view
// for a shader must not show more. src: ID of what the row binds. root: ID of the texture the view is made from. from, to: the levels
// the row shows, [from, to) in the game's numbers for the whole texture (not for a view of it); to = 0: all that `root` has.
typedef struct { uint64_t src, root; uint8_t from, to; } XnTvKey;
// Kept views are asked by all of it: Metal gives the ID of a freed view to a new one, so the row's ID alone can come back with other levels.
static inline int xnTvKept(const XnTvKey *kept, const XnTvKey *now) {
  return kept->src == now->src && kept->root == now->root && kept->from == now->from && kept->to == now->to;
}
// The levels of `root`, which has `have` and starts at the game's level `held`.
static inline void xnTvLevels(const XnTvKey *k, uint32_t held, uint32_t have, uint32_t *at, uint32_t *count) {
  *at = 0; *count = have;
  if (!k->to || !have) return;
  const uint32_t from = k->from > held ? k->from - held : 0u, to = k->to > held ? k->to - held : 0u;
  *at = from < have ? from : have - 1u;
  *count = to > *at ? (to < have ? to : have) - *at : 1u;
}

// MTLTextureType raw values (MTLTexture.h; exec_metal.m static-asserts them against the SDK).
enum {
  XN_TT_1D = 0, XN_TT_1D_ARRAY = 1, XN_TT_2D = 2, XN_TT_2D_ARRAY = 3, XN_TT_2D_MS = 4,
  XN_TT_CUBE = 5, XN_TT_CUBE_ARRAY = 6, XN_TT_3D = 7, XN_TT_2D_MS_ARRAY = 8, XN_TT_BUFFER = 9
};

typedef struct {
  uint32_t slice_base, slice_count;  // the sliceRange to pass to newTextureView (relative to the source texture)
} XnTvPlan;

// Why a plan was refused (0 = planned). Stable for logs and tests.
enum {
  XN_TV_OK = 0,
  XN_TV_SAME = 1,         // types already match: nothing to do
  XN_TV_PAIR = 2,         // the (source, wanted) pair is outside the supported matrix (1D, 3D, MS, buffer, ...)
  XN_TV_SLICES = 3,       // the source's slice count does not fit the wanted type (e.g. 2DArray[4] -> 2D)
  XN_TV_SQUARE = 4,       // a cube view needs width == height
  XN_TV_USAGE = 5,        // no MTLTextureUsageShaderRead, framebuffer-only, multisampled or an empty texture
};

// src_ty / want_ty: MTLTextureType raw values. arr: the source's arrayLength (cube textures: the number of cubes;
// Metal reports 1 for a plain cube). w, h: the source's base level size. samples: sampleCount. shader_read: the
// source's usage has MTLTextureUsageShaderRead. fb_only: isFramebufferOnly.
//
// Supported conversions (each a Metal-legal view type for the source type, same pixel format, all mip levels):
//   2D            -> 2DArray     slices [0, 1)
//   2DArray[1]    -> 2D          slices [0, 1)        (only a single-slice array: element 0 is then unambiguous)
//   2DArray[6]    -> Cube        slices [0, 6)        (width == height)
//   Cube          -> 2DArray     slices [0, 6)
//   Cube          -> CubeArray   slices [0, 6)
//   CubeArray[n]  -> 2DArray     slices [0, 6n)
//   CubeArray[1]  -> Cube        slices [0, 6)
// Everything else (1D/1DArray: the MSC 2D-mirror path; 3D; multisample; texture buffers; 2D -> Cube; ...) is refused.
static inline int xnMscTypeViewPlan(uint32_t src_ty, uint32_t want_ty, uint32_t arr, uint32_t w, uint32_t h,
                                    uint32_t samples, int shader_read, int fb_only, XnTvPlan *out) {
  if (out) { out->slice_base = 0u; out->slice_count = 0u; }
  if (src_ty == want_ty) return XN_TV_SAME;
  if (!shader_read || fb_only || samples > 1u || !w || !h || !arr) return XN_TV_USAGE;
  uint32_t count = 0u;
  switch (src_ty) {
    case XN_TT_2D:
      if (want_ty != XN_TT_2D_ARRAY) return XN_TV_PAIR;
      if (arr != 1u) return XN_TV_SLICES;
      count = 1u;
      break;
    case XN_TT_2D_ARRAY:
      if (want_ty == XN_TT_2D) {
        if (arr != 1u) return XN_TV_SLICES;
        count = 1u;
      } else if (want_ty == XN_TT_CUBE) {
        if (arr != 6u) return XN_TV_SLICES;
        if (w != h) return XN_TV_SQUARE;
        count = 6u;
      } else {
        return XN_TV_PAIR;
      }
      break;
    case XN_TT_CUBE:
      if (want_ty != XN_TT_2D_ARRAY && want_ty != XN_TT_CUBE_ARRAY) return XN_TV_PAIR;
      if (arr != 1u) return XN_TV_SLICES;
      if (w != h) return XN_TV_SQUARE;
      count = 6u;
      break;
    case XN_TT_CUBE_ARRAY:
      if (w != h) return XN_TV_SQUARE;
      if (want_ty == XN_TT_2D_ARRAY) {
        if (arr > 0xffffffffu / 6u) return XN_TV_SLICES;
        count = 6u * arr;
      } else if (want_ty == XN_TT_CUBE) {
        if (arr != 1u) return XN_TV_SLICES;
        count = 6u;
      } else {
        return XN_TV_PAIR;
      }
      break;
    default:
      return XN_TV_PAIR;
  }
  if (out) { out->slice_base = 0u; out->slice_count = count; }
  return XN_TV_OK;
}

// Why a UAV descriptor decode refused. 0 = ok.
enum {
  XN_LSF_OK = 0,
  XN_LSF_DESC = 1,     // a UAV descriptor that could not be read (bad slot / user word, pending GPU write, unmapped)
  XN_LSF_FOREIGN = 2,  // a non-null UAV descriptor that is not one of our view rows (raw hardware T#)
  XN_LSF_ROW = 3,      // a view-row UAV whose row is 0 or out of range
};

// The view-row descriptor (gfx view writer; exec_native_bind.c BIND_OP_VIEW): w[0] magic, w[4] row (low 24 bits), w[5] generation, w[6]
// == ~w[4].
enum { XN_LS_VIEW_MAGIC = 0x54230001u };

// One UAV slot's 8 guest descriptor words (read_ok: they were read). Returns XN_LSF_OK with *row set to the view row
// the descriptor names (whatever its generation), XN_LSF_OK with *row = 0 for a null descriptor (all words zero), else
// the refusal. max_r: an extra exclusive bound on the row (UINT32_MAX: none).
static inline int xnLsUavDesc(int read_ok, const uint32_t w[8], uint32_t view_rows, uint32_t max_r, uint32_t *row) {
  *row = 0u;
  if (!read_ok || !w) return XN_LSF_DESC;
  uint32_t any = 0u;
  for (int i = 0; i < 8; i++) any |= w[i];
  if (!any) return XN_LSF_OK;
  if (((w[0] ^ XN_LS_VIEW_MAGIC) | (w[6] ^ ~w[4])) != 0u) return XN_LSF_FOREIGN;
  const uint32_t r = w[4] & 0xffffffu;
  if (r == 0u || r >= view_rows || r >= max_r) return XN_LSF_ROW;
  *row = r;
  return XN_LSF_OK;
}

// gpuEnv.tag = the op index, with the ticket's dirty slot (exec_rb_slots.h) + 1 in bits 31..25 when slot1 != 0 (the op then keeps its low
// 25 bits: diagnostics only). The legacy MSL (images.metal g_mark_slot, emit2 v2_mark_uav) reads env.tag >> 25 and accepts 1..64: its
// image writes mark that slot row as well as the global UAV bitset.
enum { XN_ENV_TAG_SLOT_SHIFT = 25u, XN_ENV_TAG_OP_MASK = (1u << 25) - 1u, XN_ENV_TAG_SLOT_MAX = 64u };
static inline uint32_t xnEnvTag(uint32_t op, uint32_t slot1) {
  if (!slot1 || slot1 > XN_ENV_TAG_SLOT_MAX) return op;
  return (op & XN_ENV_TAG_OP_MASK) | (slot1 << XN_ENV_TAG_SLOT_SHIFT);
}

// Raw Metal values (exec_metal.m static-asserts them against the SDK).
enum {
  XN_PF_R8UINT = 13u, XN_PF_R32UINT = 53u, XN_PF_R32SINT = 54u, XN_PF_RG32UINT = 103u, XN_PF_RG32SINT = 104u,
  XN_TU_SHADER_WRITE = 0x02u, XN_TU_SHADER_ATOMIC = 0x20u,
};
enum {
  XN_ATOM_REFUSE = 0,   // fallback reason 7 (r7_atom), unchanged
  XN_ATOM_NATIVE = 1,   // atomic-capable R32Uint: the MSC bind is native
  XN_ATOM_PAR_RG = 2,   // never returned: a 32-bit MSC atomic on a 64-bit RG32 texel is UB; RG32 atomics are 64-bit ulong atomics
  XN_ATOM_PAR_R8 = 3,   // parity: writable R8Uint (parity_mode >= 2; on by default via XNATIVE_MSC_R32_ATOMIC_FIX)
};
// An atomic_u32 (== 1, 32-bit) UAV of view class vcls whose row texture has metal_fmt / usage. Parity: the legacy fallback (gpuc-MSL
// e2EmitImg is_atom) runs the same 32-bit texture atomic AIR intrinsic on the same texture, so binding it on MSC changes only which
// compiled program performs it. parity_mode 0 or 1: native only; 2: R8Uint parity, gated on ShaderWrite so read-only R8Uint rows are
// never bound as atomic UAVs (Metal forbids ShaderAtomic on R8Uint).
static inline int xnMscAtomParityOk(uint32_t vcls, uint32_t metal_fmt, uint32_t usage, int parity_mode) {
  if (vcls != 1u) return XN_ATOM_REFUSE;
  if (metal_fmt == XN_PF_R32UINT && (usage & XN_TU_SHADER_ATOMIC)) return XN_ATOM_NATIVE;
  if (parity_mode >= 2 && metal_fmt == XN_PF_R8UINT && (usage & XN_TU_SHADER_WRITE)) return XN_ATOM_PAR_R8;
  return XN_ATOM_REFUSE;
}

// Metal API Validation (Metal Feature Set Tables / MSL §6.16.4.6) permits MTLTextureUsageShaderAtomic (0x20) only on:
// - R32Uint (53) / R32Sint (54): single-sample 1D/1DArray/2D/2DArray/Cube/CubeArray/3D (private, or SharedLinear 2D linear
//   buffer-backed).
// - RG32Uint (103): single-sample private texture on Apple9+ (atomic64_ok != 0); SharedLinear leaves RG32Uint 64-bit atomics to
//   PrivateTwin (upgrade_tex_usage -> to_private=YES).
// Metal rejects it on R8Uint (13), RG32Sint (104), RG32Float (105), R32Float (55), RGBA8, BC*, depth / stencil, packed 16-bit, sRGB, and
// all multisampled textures.
static inline int xnTexTypeAllowsShaderAtomic(uint32_t tex_type, uint32_t samples) {
  if (samples > 1u) return 0;
  switch (tex_type) {
    case XN_TT_1D: case XN_TT_1D_ARRAY:
    case XN_TT_2D: case XN_TT_2D_ARRAY:
    case XN_TT_CUBE: case XN_TT_CUBE_ARRAY:
    case XN_TT_3D:
      return 1;
    default:
      return 0;
  }
}
static inline int xnMtlFmtAllowsShaderAtomic(uint32_t metal_fmt, int atomic64_ok, int shared_lin) {
  if (metal_fmt == XN_PF_R32UINT || metal_fmt == XN_PF_R32SINT) return 1;
  if (metal_fmt == XN_PF_RG32UINT) return atomic64_ok && !shared_lin;
  return 0;
}
static inline int xnTexAllowsShaderAtomic(uint32_t metal_fmt, uint32_t tex_type, uint32_t samples,
                                          int atomic64_ok, int shared_lin) {
  if (shared_lin && tex_type != XN_TT_2D) return 0;
  return xnTexTypeAllowsShaderAtomic(tex_type, samples) &&
         xnMtlFmtAllowsShaderAtomic(metal_fmt, atomic64_ok, shared_lin);
}
// Effective MSC atomic parity mode: explicit XNATIVE_MSC_ATOM_PARITY (>= 0) wins (0/1/2); otherwise XNATIVE_MSC_R32_ATOMIC_FIX (default
// 1) selects mode 2, and 0 mode 0.
static inline int xnMscAtomParityResolve(int explicit_parity, int r32_fix_on) {
  if (explicit_parity >= 0) return explicit_parity <= 0 ? 0 : explicit_parity >= 2 ? 2 : 1;
  return r32_fix_on ? 2 : 0;
}

// Raw mirrors of gpuc's MSC ABI (src/gpuc/backend/dxil_abi.h; exec_metal.m static-asserts them): the stage flag
// DXIL_ABI_F_LEGACY_ONLY and the DX_BIND_UAV DxilResEntry.atomic_u32 value DX_ATOM_U64. XN_MSC_FB_ATOM64 is the MSC
// fallback reason bucket of a 64-bit image atomic that cannot run on MSC ([MSC] / [MSC_PS] "12:"), XN_MSC_FB_N the count.
enum { XN_ABI_F_LEGACY_ONLY = 0x80u, XN_ATOM_U64 = 2u, XN_ATOM_U32_ONLY = 3u, XN_MSC_FB_ATOM64 = 12u, XN_MSC_FB_RAY_PACK = 13u, XN_MSC_FB_N = 14u };

// A draw / dispatch whose stage ABIs (either one) carry DXIL_ABI_F_LEGACY_ONLY never binds on MSC: it goes to its legacy pipeline before
// any heap or bind work (reason XN_MSC_FB_ATOM64). gpuc does not emit the flag at present.
static inline int xnMscLegacyOnly(uint32_t abi_flags_a, uint32_t abi_flags_b) {
  return ((abi_flags_a | abi_flags_b) & XN_ABI_F_LEGACY_ONLY) != 0u;
}
// The legacy route's ulong atomic_max/min needs RG32Uint storage with ShaderAtomic (MSL §6.16.4.6; Apple9).
// Metal rejects MTLTextureUsageShaderAtomic on RG32Sint (only R32Uint, R32Sint, RG32Uint are valid).
// Anything else (RG32Sint, RG32Float, no ShaderAtomic) must not run the op.
static inline int xnAtom64BackingOk(uint32_t metal_fmt, uint32_t usage) {
  return metal_fmt == XN_PF_RG32UINT && (usage & XN_TU_SHADER_ATOMIC) != 0u;
}
// Static gate, before any row is resolved: may msc_bind_stage bind a DX_BIND_UAV entry with this atomic_u32 at all? 0 (plain) and 1
// (32-bit, row-checked by xnMscAtomParityOk) yes; DX_ATOM_U64 (RWTexture2D<uint64_t>) only on Apple9 (apple9: d->atomic64Ok) with
// XNATIVE_MSC_ATOM64 on (enabled); any other value never (fail closed). NO: the draw / dispatch runs its legacy pipeline (reason
// XN_MSC_FB_ATOM64).
static inline int xnMscUavBindable(uint32_t atomic_u32, int apple9, int enabled) {
  if (atomic_u32 == XN_ATOM_U64) return apple9 && enabled;
  return atomic_u32 <= 1u || atomic_u32 == XN_ATOM_U32_ONLY;
}
// A DX_ATOM_U32_ONLY UAV is used exclusively by DXOP_GET_DIMS (is_null)-guarded 32-bit image atomics, so a null slot binds textureViewID
// 0 cleanly without falling back to legacy.
static inline int xnMscUavNullAsZero(uint32_t atomic_u32) {
  return atomic_u32 == XN_ATOM_U32_ONLY;
}
// The row check of a DX_ATOM_U64 entry. MSC's RWTexture2D<uint64_t> atomic is air.atomic_{max,min}_explicit_ texture_2d.u.v4i64 on the
// bound texture (the row's write view: its gpuResourceID goes in the heap like a 32-bit atomic's R32Uint view): the view must be RG32Uint
// (view_fmt) over RG32Uint storage with ShaderAtomic (base_fmt, base_usage: the parent's for a view), on Apple9 with XNATIVE_MSC_ATOM64
// on. 1 only for a DX_ATOM_U64 entry meeting all of that; anything else (RG32Float / RG32Sint / R32 rows, no ShaderAtomic, pre-Apple9,
// switch off, not a U64 entry) 0: the legacy fallback runs instead (its in-shader kind guard and atom64_legacy_ok cover those rows).
static inline int xnMscUavBindable64(uint32_t atomic_u32, int apple9, int enabled, uint32_t view_fmt, uint32_t base_fmt,
                                     uint32_t base_usage) {
  return atomic_u32 == XN_ATOM_U64 && apple9 && enabled && view_fmt == XN_PF_RG32UINT &&
         xnAtom64BackingOk(base_fmt, base_usage);
}

// Sink for the DX_ATOM_U64 UAVs whose legacy op is skipped (XNATIVE_MSC_ATOM64_SINK, default 1).
// A DX_ATOM_U64 entry may be bound to an RG32Float target without ShaderAtomic: class float is not the entry's uint. The legacy MSL (gpuc
// emit2.c atom64 arm, static slot) runs the op only under
// ns_[vs].write_or_compare_id != 0 && ((ns_[vs].flags >> 12) & 3u) == 1u
// so on such a row the legacy draw does everything except the atomic. A format view cannot do that (Metal allows ShaderAtomic only on
// R32Uint / R32Sint / RG32Uint storage), and running the atomic would change the row.
// gpuc (dxil_emit.c) guarantees that a DX_ATOM_U64 entry is used only by void dx.op.atomicBinOp.i64 umax / umin on a static 2D view, each
// guarded by x < width && y < height of the bound texture; dxAllocResIdxEx refuses the stage if the entry has any other use. So nothing
// the shader computes elsewhere depends on which texture the entry binds. Binding a private 1x1 RG32Uint + ShaderAtomic texture (the
// sink, read by nothing) makes the op a write to the sink's texel (0,0) at most: the same as the legacy skip.
enum { XN_A64_KEEP = 0, XN_A64_SINK = 1 };
// Bit position of the view class in NativeSlot.flags (gpuc access2.h NATIVE_SLOT_VCLS_SHIFT; exec_metal.m asserts it).
enum { XN_SLOT_VCLS_SHIFT = 12u };
// The legacy atom64 guard (above), on the static slot the legacy pipeline reads.
static inline int xnLegacyAtom64Runs(uint64_t write_id, uint32_t slot_flags) {
  return write_id != 0ull && ((slot_flags >> XN_SLOT_VCLS_SHIFT) & 3u) == 1u;
}
// sink_on: XNATIVE_MSC_ATOM64_SINK; atomic_u32: the entry's DxilResEntry.atomic_u32; static_slot: bp_slot != 0xfffe; write_id /
// slot_flags: the slot msc_bind_stage resolved; want_ty: the entry's MTLTextureType. XN_A64_SINK only when the legacy op provably does
// not run; XN_A64_KEEP otherwise.
static inline int xnMscAtom64Route(int sink_on, uint32_t atomic_u32, int static_slot, uint64_t write_id,
                                   uint32_t slot_flags, uint32_t want_ty) {
  if (!sink_on || atomic_u32 != XN_ATOM_U64 || !static_slot || want_ty != XN_TT_2D) return XN_A64_KEEP;
  return xnLegacyAtom64Runs(write_id, slot_flags) ? XN_A64_KEEP : XN_A64_SINK;
}

// Where a reason-7 fallback came from ([MSC_R7], [MSC_DIAG <st> r7]): msc_bind_stage has eight such exits. Counted per stage on every
// failing bind attempt.
enum {
  XN_R7_SRV_NOVIEW = 0,   // SRV row without a view object (rowMeta.view_h)
  XN_R7_SRV_TYPE = 1,     // SRV view type != declared and no type view
  XN_R7_SRV_1D = 2,       // SRV 1D / 1DArray without an MSC 2D mirror
  XN_R7_UAV_TY = 3,       // UAV row without a write object, or its type != declared
  XN_R7_UAV_ATOM = 4,     // DX_ATOM_U32 UAV whose row is not R32Uint + ShaderAtomic (xnMscAtomParityOk)
  XN_R7_UAV_NOROW = 5,    // atomic UAV whose slot names no view row
  XN_R7_UAV_1D = 6,       // UAV 1D / 1DArray without an MSC 2D mirror
  XN_R7_UAV_1DCAP = 7,    // more than 16 distinct 1D UAV rows
  XN_R7_N = 8
};
static inline const char *xnR7Name(uint32_t why) {
  static const char *const n[XN_R7_N] = {"srv_noview", "srv_type", "srv_1d", "uav_ty",
                                         "uav_atom", "uav_norow", "uav_1d", "uav_1dcap"};
  return why < XN_R7_N ? n[why] : "?";
}

#endif
