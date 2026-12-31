// dxil_emit.c: Direct V2Func + BindPlan -> DXIL SM 6.6 -> Apple Metal Shader Converter 4.0.4 backend.
#include "dxil_emit.h"
#include "dxil_bc.h"
#include "dxil_fmt.h"
#include "msc_host.h"
#include "xn_group_list.h"
#include "xn_between.h"
#include "shader.h"
int gpuNearBarrier(uint8_t **lib, size_t *size);   // compile/metal.c
int gpuReworkLibrary(uint8_t **lib, size_t *size, int want_cut, const uint8_t *kinds, uint32_t nkinds);   // compile/metal.c
int shaderNoMetalTools(void);   // compile/metal.c
#include "../v2/tables2.h"
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// DXIL 1.6 opcodes
enum {
  DXOP_SET_MESH_OUTPUT_COUNTS = 168, DXOP_EMIT_INDICES = 169, DXOP_STORE_VERTEX_OUTPUT = 171,
  DXOP_LOAD_INPUT = 4, DXOP_STORE_OUTPUT = 5,
  DXOP_FABS = 6, DXOP_SATURATE = 7, DXOP_ISNAN = 8, DXOP_ISINF = 9, DXOP_ISFINITE = 10,
  DXOP_COS = 12, DXOP_SIN = 13, DXOP_EXP = 21, DXOP_FRC = 22, DXOP_LOG = 23,
  DXOP_SQRT = 24, DXOP_RSQRT = 25, DXOP_ROUND_NE = 26, DXOP_ROUND_NI = 27,
  DXOP_ROUND_PI = 28, DXOP_ROUND_Z = 29,
  DXOP_BFREV = 30, DXOP_COUNTBITS = 31, DXOP_FIRSTBIT_LO = 32, DXOP_FIRSTBIT_HI = 33, DXOP_FIRSTBIT_SHI = 34,
  DXOP_FMAX = 35, DXOP_FMIN = 36, DXOP_IMAX = 37, DXOP_IMIN = 38, DXOP_UMAX = 39, DXOP_UMIN = 40,
  DXOP_FMAD = 46, DXOP_FMA = 47, DXOP_IMAD = 48, DXOP_UMAD = 49, DXOP_IBFE = 51, DXOP_UBFE = 52, DXOP_BFI = 53,
  DXOP_CB_LOAD_LEGACY = 59,
  DXOP_SAMPLE = 60, DXOP_SAMPLE_BIAS = 61, DXOP_SAMPLE_LEVEL = 62, DXOP_SAMPLE_GRAD = 63,
  DXOP_SAMPLE_CMP = 64, DXOP_SAMPLE_CMP_LZ = 65,
  DXOP_TEX_LOAD = 66, DXOP_TEX_STORE = 67, DXOP_BUF_LOAD = 68, DXOP_BUF_STORE = 69,
  DXOP_GET_DIMS = 72, DXOP_TEX_GATHER = 73, DXOP_TEX_GATHER_CMP = 74,
  DXOP_ATOMIC_BINOP = 78, DXOP_ATOMIC_CMPXCHG = 79,
  DXOP_BARRIER = 80, DXOP_CALC_LOD = 81, DXOP_DISCARD = 82,
  DXOP_DERIV_COARSEX = 83, DXOP_DERIV_COARSEY = 84,
  DXOP_DERIV_FINEX = 85, DXOP_DERIV_FINEY = 86, DXOP_COVERAGE = 91,
  DXOP_THREAD_ID = 93, DXOP_GROUP_ID = 94, DXOP_TID_IN_GROUP = 95, DXOP_FLAT_TID_IN_GROUP = 96,
  DXOP_WAVE_LANE_IDX = 111, DXOP_WAVE_ANY_TRUE = 113, DXOP_WAVE_ALL_TRUE = 114,
  DXOP_WAVE_BALLOT = 116, DXOP_WAVE_READ_LANE = 117, DXOP_WAVE_READ_FIRST = 118,
  DXOP_WAVE_ACTIVE_OP = 119, DXOP_WAVE_ACTIVE_BIT = 120, DXOP_QUAD_READ_LANE = 122, DXOP_QUAD_OP = 123,
  DXOP_F32_TO_F16 = 130, DXOP_F16_TO_F32 = 131, DXOP_WAVE_PREFIX_CNT = 136,
  DXOP_RAW_BUF_LOAD = 139, DXOP_RAW_BUF_STORE = 140,
  DXOP_ANNOTATE_HANDLE = 216, DXOP_CREATE_HANDLE_BINDING = 217, DXOP_CREATE_HANDLE_HEAP = 218,
  DXOP_IS_HELPER_LANE = 221,
};

#define DX_SLOT_DYN 0xfffdu

// DXIL ResourceKind (w0 & 0xff)
enum {
  DXRK_TEX1D = 1, DXRK_TEX2D = 2, DXRK_TEX3D = 4, DXRK_TEXCUBE = 5,
  DXRK_TEX1DA = 6, DXRK_TEX2DA = 7, DXRK_TEXCUBEA = 9,
  DXRK_TYPEDBUF = 10, DXRK_RAWBUF = 11, DXRK_CBUFFER = 13, DXRK_SAMPLER = 14,
  DXRK_F_UAV = 4096u, DXRK_F_CMP_SAMP = 32768u,
};
// DXIL ComponentType (w1)
enum { DXCT_I32 = 4, DXCT_U32 = 5, DXCT_U64 = 7, DXCT_F32 = 9 };

enum { DX_MS_ZERO = 3 + 32, DX_MS_SIGS = 1 + 2 + 31 };
typedef struct {
  unsigned src, first, width; // input dword range, or DX_MS_ZERO for an unbound semantic
  unsigned half;              // 0 = full, 1 = low, 2 = high
  unsigned sig;
} DxMeshElement;

typedef struct {
  DxVal parts[64];
  uint8_t nparts;
} MultiRes;

typedef struct {
  const V2Func       *fn;
  const BindPlan     *bp;
  const VariantProof *vp;
  uint8_t            *slot_agree;     // [bp->nslots], and inst_agree by instruction: all uses of the texture's values agree on their kind (V2_GUESS_KINDS)
  uint8_t            *inst_agree;
  uint64_t            open_view[4];   // plan slots whose fact dxDropSampledInts dropped
  DxilMod            *m;
  DxilAbi            *abi;

  // Per-V2Block mapping
  uint32_t *blk_entry; // V2Block -> initial DxilMod bb
  uint32_t *blk_exit;  // V2Block -> final DxilMod bb (after any exec-guard splits)

  // Per-V2Val mapping
  DxVal    *vmap;      // canonical DxVal (I32 for U32/I32/F32, I1 for BOOL, I64 for U64)
  uint32_t *v_bp_slot; // BindPlan slot for LOAD_CB/RESOLVE_VIEW/RESOLVE_SAMP/LOAD_BD (UINT32_MAX if none; 0xfffe = raw static uw/off; 0xfffffffe = PHI of slots)
  uint16_t *v_raw_uw;  // when v_bp_slot == 0xfffe: user_word
  uint32_t *v_raw_off; // when v_bp_slot == 0xfffe: first_byte
  uint32_t *v_phi_inst;// V2Inst index of the V2_OP_PHI whose arms are static SMEM_LOAD slots
  uint8_t  *v_is_csamp;// 1 if RESOLVE_SAMP resolved to const sampler index (stored in v_bp_slot)
  MultiRes *mres;      // multi-word results indexed by V2Val (allocated lazily only for multi-word defs)
  int32_t  *mres_idx;  // V2Val -> index in mres[] (-1 if none)
  uint32_t  nmres, cap_mres;

  // Dynamic slot PHIs (for PHI-of-descriptors like WL 1240 inst=3431)
  struct {
    DxVal    phi_val;
    DxVal    vcls_phi; // DX_VAL_NONE unless comp_cls == 3u (DX_COMP_ANY)
    uint32_t v2_phi_inst;
    uint8_t  bind_kind;
    uint8_t  dim;
    uint8_t  comp_cls; // 0=F32, 1=U32, 2=I32, 3=ANY
  } slot_phis[64];
  uint32_t n_slot_phis;

  // Per-V2Inst BindPlan slot & inferred component class (0=F32, 1=U32, 2=I32)
  uint32_t *inst_bp_slot;
  uint16_t *inst_raw_uw;
  uint32_t *inst_raw_off;
  uint8_t  *slot_comp_cls; // [bp->nslots]: inferred 0=F32, 1=U32, 2=I32
  uint8_t  *inst_comp_cls; // [fn->ninst]: inferred 0=F32, 1=U32, 2=I32

  // Cached entry-block handles (created lazily in entry block)
  DxVal     res_handle[DXIL_MAX_RES_HEAP];
  uint32_t  res_handle_bb[DXIL_MAX_RES_HEAP];
  uint8_t   res_handle_cls[DXIL_MAX_RES_HEAP];   // the element type it was made with (LEAN_HANDLE)
  DxVal     lean_hi4[2], lean_span;              // LEAN_BAND: buffer numbers of the two halves of the address space, reach of the second
  DxVal     buf_size_v[DXIL_MAX_RES_HEAP];
  DxVal     samp_handle[DXIL_MAX_SAMP_HEAP];
  DxVal     user_cb_handle;
  uint32_t  prologue_bb; // dedicated block 0 for entry handles/sysvals -> branches to blk_entry[0]

  // Cached sysvals in prologue_bb
  DxVal     gid[3];
  DxVal     group_list[3];   // dxGroupListWord
  DxVal     tid[3];
  DxVal     flat_tid;

  // Carry companion map: V2Inst index of CARRY_ADD/SUB -> carry bool DxVal
  DxVal    *inst_carry;
  uint8_t  *v_is_rodata_wb; // 1 if LOAD_WB produced a .rodata (0xc500) base

  // Optional .rodata & groupshared LDS state
  int       ro_inited, ft_inited;   // the program's words, the format table (LEAN_TABLE)
  uint32_t  ro_nwords;
  uint32_t  lds_nwords;

  // Wave B: Global resident MSC heap + RootCB0 + dynamic descriptors
  int       uses_global_heap;
  int       uses_global_write;
  int       uses_global_tex_read;
  int       has_dyn_samp;
  uint8_t  *bp_uav_buf; // [bp->nslots]: bit0=written/stored, bit1=atomic
  struct { uint16_t uw; uint32_t off; uint8_t flags; } raw_uav_bufs[64];
  uint32_t  n_raw_uav_bufs;
  int       has_dyn_buf_atomic;
  int       has_glob_atomic;
  int       has_rw_tex_alias;
  uint8_t  *tex_fence;     // [ninst] or NULL: this image read needs a fence in front (dxTexFences)
  int       has_sync_ops;
  int       has_dev_wr;
  int       has_raw_rd;
  int       has_img_atomic;
  int       has_tex_rd;
  int       has_tex_wr;
  int       has_tex_waw_bar;
  int       has_coh_mem;
  int       own_fence;     // a fence of the program itself (V2_OP_FENCE) that counts, beside its barriers
  int       uav_barrier;   // a group barrier that also orders buffers and pictures
  int       has_real_bar;
  DxVal     static_res_base;
  DxVal     static_samp_base;
  DxVal     view_rows_v;
  DxVal     samp_rows_v;
  DxVal     addr_hi0_v;
  DxVal     addr_hi1_v;
  DxVal     samp_lo_v;
  DxVal     band_base_v;
  DxVal     has_samp_v;
  DxVal     hi0_sh_v;
  DxVal     hi1_sh_v;
  DxVal     dummy_base_v;
  DxVal     views_meta_h;
  DxVal     uav_dirty_h;
  struct {
    uint8_t  is_write;
    uint8_t  non_uniform;
    uint8_t  key_kind; // 0=64-bit ptr, 1=raw32 desc, 2=wb dyn base
    V2Val    k_lo;
    V2Val    k_hi;
    V2Val    k_dyn;
    int32_t  off;
    DxVal    h;
    DxVal    boff;
    DxVal    in_ap;
  } band_cache[16];
  uint32_t  band_cache_bb;
  uint32_t  band_cache_n;
  uint32_t  band_cache_next;
  DxVal    *v_wb_lo;       // [nval] dynamic LOAD_WB lo32
  DxVal    *v_wb_hi;       // [nval] dynamic LOAD_WB hi32
  DxVal   (*v_cb_vd)[4];   // [nval][4] dynamic LOAD_CB / LOAD_BD V# words
  DxVal    *v_view_cls;    // [nval] dynamic RESOLVE_VIEW vcls (i32: 0=f32,1=u32,2=i32)

  // Mesh shader (ms_6_6) state
  uint32_t ms_exit;
  DxVal ms_count, ms_prim[2], ms_number;
  // Raw guest dwords. Slots 0..2 are position/clip exports, 3..34 are parameters.
  DxVal ms_raw[2][DX_MS_ZERO][4];
  DxMeshElement ms_out[DX_MS_SIGS];
  DxVal vs_id[2], vs_index[2];
  unsigned vs_index_sig[2];
  unsigned ms_nout, ms_gates[128], ms_ngates;
  DxAsk *asks; uint32_t nask, cap_ask;   // LEAN_TURNS: the questions of the whole wave, for dxilAskOnce

  // Pixel shader (ps_6_6) state
  int       is_pixel;
  int       ps_has_kills;
  uint32_t  ps_pos_sig;
  uint32_t  ps_front_sig;
  uint32_t  ps_bary_sig;
  uint8_t   ps_bary_interp;
  DxVal     ps_pl_base[7];         // LEAN_PLANE: i, j, their steps along x and y, 1 / determinant (made once in the prologue)
  DxVal     ps_plane[32][4][3];    // LEAN_PLANE: [attr][channel] -> P0, P10, P20 (DX_VAL_NONE until used)
  uint32_t  ps_attr_sig[32][3];    // [attr][0=a,1=l,2=h] -> DXIL input sig id (UINT32_MAX if unused)
  uint32_t  ps_attr_z_sig[32];     // [attr] -> split float3 Z input sig id (UINT32_MAX if not split)
  uint8_t   ps_attr_is_f16[32][3]; // 1 if compactAttrs half4 input
  uint32_t  ps_rt_sig[8];          // [rt] -> DXIL output sig id (UINT32_MAX if unused)
  uint8_t   ps_rt_is_int[8];       // 1 if uint or sint target (storeOutput.i32)
  uint8_t   ps_int_rt_mask;        // bitmask for IRCompilerSetIntRTMask
  uint32_t  ps_depth_sig;
  int       ps_depth_less;   // LEAN_DEPTH: never behind the pixel's own depth (dxDepthOneWay)
  int       ps_depth_more;   // LEAN_DEPTH: never in front of it
  uint32_t  ps_stencil_sig;
  uint32_t  ps_cov_sig;
  DxVal     ps_rt_slot[8][4];      // local alloca i32* for each exported RT channel
  DxVal     ps_depth_slot;
  DxVal     ps_stencil_slot;
  DxVal     ps_cov_slot;
  DxVal     ps_valid_slot, ps_covered;

  int       alloc_atom64;  // R86-26: dxAllocResIdxEx called from the 64-bit image atomic arm
  int       alloc_atom32;  // R86-69: dxAllocResIdxEx called from the 32-bit image atomic arm
  uint8_t   uav_non_atom32[DXIL_MAX_RES_HEAP]; // R86-69: 1 if DX_BIND_UAV has any non-atom32 use (e.g. image_store)
  int       native_f16;    // R86-69B: XNATIVE_GPUC_NATIVE_F16 (default 1)
  uint8_t   exact_rcp;     // SHADER_FORM_RCP: 1/x without the flags that let Apple's compiler take its quick one
  uint32_t  fp_fmf;        // R86-69B: XNATIVE_GPUC_DXIL_FMF (default 0x18u; UnsafeAlgebra/NoNaNs/NoInfs strictly OFF)

  struct DxOnce_ *once;     // LEAN_ONCE: descriptors worked out once (dxil_once.h), or NULL

  int       failed;
  char      why[160];
} DxEmit;

void (*gpuc2DxilTypedTap)(unsigned path, unsigned fmt, unsigned cnt, int store);
int (*gpuc2DxilBlobTap)(const uint8_t *dxil, size_t n);
void (*gpuc2DxilSharedTap)(const V2Func *fn, const V2Inst *in);
void (*gpuc2DxilFuncTap)(const V2Func *fn);
int gpuc2DxilShareAll;
static inline void dxTbTap(unsigned path, unsigned fmt, unsigned cnt, int store) {
  if (gpuc2DxilTypedTap) gpuc2DxilTypedTap(path, fmt, cnt, store);
}

// Shorter forms of the same result, one bit each, off by default while they are measured (XNATIVE_LEAN=<bits>).
enum {
  LEAN_RTZ = 1,       // half rounding toward zero once, not twice (dxEmitPsInterp)
  LEAN_RANGE = 2,     // one compare against a limit made at the start, per word of a raw buffer
  LEAN_HANDLE = 4,    // handles of the draw's own table made once at the start, not again in every block
  LEAN_ZERO = 8,      // the zero rule of the legacy multiply as two selects, without a joined condition
  LEAN_QUAD = 16,     // a neighbour of the pixel quad read as such
  LEAN_BAND = 32,     // the 1 GB buffer of a 32-bit pointer found with 32-bit steps
  LEAN_CEILING_ZERO = 64,  // no zero rule at all: 0 times infinity is not 0. Only for the programs of kXnPlainMul (xn_one_lane.h) and for counting
  LEAN_OWN = 256,          // a branch asks its own lane instead of the whole group where the text route proves it (v2PlanPromotions); compute stage, waves of 32: where dxOwnAsks (dxil_alone.h) proves it, which finds all that v2PlanPromotions finds and more
  LEAN_PLANE = 512,        // an attribute the shader interpolates by hand: its three corner values as the text route finds them (pixelBaryPlane)
  LEAN_FORMAT = 1024,      // a data format known only at run time: a branch to the code of that format, instead of the results of all formats and a choice at the end
  LEAN_F64 = 2048,         // 64-bit float addition in whole numbers (dxil_f64.h); without it such a program stays on the old text
  // A group question (is anyone here, the first lane's value) hears helper pixels too. DXIL leaves them out unless told otherwise. Then a part only a helper pixel
  // needs is skipped, and its covered neighbour reads a value that was never worked out (ds_swizzle, slopes): the edges of the ground's triangles.
  LEAN_PAIRS = 262144,        // not read here: build2.c (b2ResolveInterpF32), native interpolation for pairs behind a loop
  LEAN_HELPERS = 65536,
  LEAN_QUAD_MESH = 524288,    // LEAN_QUAD in mesh shaders: the ground's tessellation reads its neighbours 105 to 118 times; with a computed lane Apple's compiler runs out of registers there (1,296 bytes a lane in memory, 176 with this)
  LEAN_QUAD_GROUP = 131072,   // "is anyone here" asks the four pixels of a quad, the group size of our Metal text (pixel.c), not the chip's group: the same picture, as fast (runs/wreck/q/ground-groups)
  LEAN_DEPTH = 32768,      // pixel stage: a depth that is always min(something, the pixel's own depth) is declared as such, so hidden pixels can be thrown away before they are drawn
  LEAN_HALF = 16384,       // pixel stage: texture reads that return half numbers (d16) take this route too, instead of sending the whole shader to the Metal text
  LEAN_ONE_LANE = 1048576,    // mesh and compute stage: every thread is one console lane that asks only itself, instead of 64 threads with two (mesh) and questions to the group
  LEAN_CLASS = 4194304,       // the class of a float against a fixed mask as range tests on its bits (dxil_class.h)
  LEAN_ALONE = 8388608,       // compute stage: LEAN_ONE_LANE where dxAlone (dxil_alone.h) proves that a lane alone does the same as with its neighbours
  LEAN_GATHER = 33554432,     // compute stage: a gather at a level of its own (image_gather4_l, _l_o) as four reads at the texels' centres, as g_gather of images.metal does
  LEAN_INSIDE = 16777216,     // no check of an address in group memory that cannot leave it (dxil_range.h)
  LEAN_ROUNDS = 134217728,    // compute stage: a barrier in a loop that every wave of the group leaves at a time of its own (dxilCountRetiredWaves); without it such a program goes to the Metal text
  LEAN_OWN_PIXEL = 536870912, // pixel stage: LEAN_OWN's idea with the proof of alone2.c: a lane answers "does any lane need this" for itself wherever v2Alone proves that nobody can tell
  LEAN_TURNS = 4096,          // PARKED, in no set of forms: compute stage, a 64-lane wave alone in its group: a yes/no or mask question of the wave meets once, not twice, and each half writes one word (dxilAskOnce)
  LEAN_TABLE = 67108864,      // compute stage: a buffer format known only at run time is looked up in a constant table (each component's place and width, the kind of number) and only the wanted components are decoded or encoded
  LEAN_ONCE = 268435456,      // compute stage: a descriptor out of memory is worked out once for all reads through it (dxil_once.h)
  LEAN_STRAIGHT = 128      // a picture read that may find no picture reads the stand-in and drops the result, without a branch
};
// The exact ones that make the pixel shaders of xn_short_pixels.h shortest. A program asks for them with GPU_F_SHORT_PIXEL.
enum { kShortPixelForms = LEAN_RANGE | LEAN_HANDLE | LEAN_QUAD | LEAN_BAND | LEAN_STRAIGHT | LEAN_OWN | LEAN_PLANE | LEAN_HELPERS | LEAN_QUAD_GROUP | LEAN_HALF | LEAN_DEPTH };
// Compute programs with GPU_F_PROVEN: only forms that give the same bits for every program.
enum { kProvenForms = LEAN_RANGE | LEAN_HANDLE | LEAN_BAND | LEAN_STRAIGHT | LEAN_CLASS | LEAN_ALONE | LEAN_INSIDE | LEAN_GATHER };
// Pixel programs with GPU_F_PROVEN: the same promise.
enum { kProvenPixelForms = LEAN_QUAD | LEAN_OWN_PIXEL };   // and what opt2.c does for optProvenPixel
_Static_assert(kShortPixelForms == 246710, "the forms that were compared: 197558 bit for bit (runs/research/shader-factory/bary); LEAN_HALF and LEAN_DEPTH change only 8d865fbe among the short shaders (runs/research/fire/halfsame.py)");
static _Thread_local unsigned t_dx_lean;   // for the program this thread translates now, set by gpuc2EmitDxilEx
static unsigned dxLeanFor(const gpuProgram *p) {
  static int v = -1;
  if (v < 0) { const char *t = getenv("XNATIVE_LEAN"); v = t ? atoi(t) : 0; }
  return (unsigned)v | (p->stage == GPU_PIXEL && (p->flags & GPU_F_SHORT_PIXEL) ? (unsigned)kShortPixelForms : 0u) |
         (p->stage == GPU_PIXEL && (p->flags & GPU_F_HELPERS) ? (unsigned)LEAN_HELPERS : 0u) |
         (p->stage == GPU_PIXEL && shaderNoMetalTools() ? (unsigned)LEAN_PLANE : 0u) |   // else a fifth of all pixel programs would need the text route
         (p->stage == GPU_VERTEX && (p->flags & GPU_F_LEAN_GEOMETRY) ? (unsigned)LEAN_FORMAT : 0u) |
         (p->stage == GPU_MESH && (p->flags & GPU_F_MESH_FORMAT) ? (unsigned)LEAN_FORMAT : 0u) |
         (p->stage == GPU_COMPUTE && (p->flags & GPU_F_FORMAT_TABLE) ? (unsigned)LEAN_TABLE : 0u) |
         (p->stage == GPU_COMPUTE && (p->flags & GPU_F_ONE_LANE) ? (unsigned)(LEAN_ONE_LANE | LEAN_RANGE | LEAN_HANDLE | LEAN_BAND | LEAN_STRAIGHT) | (p->flags & GPU_F_PLAIN_MUL ? (unsigned)LEAN_CEILING_ZERO : 0u) : 0u) |
         (p->stage == GPU_MESH && (p->flags & GPU_F_ONE_LANE) ? (unsigned)(LEAN_ONE_LANE | LEAN_RANGE | LEAN_HANDLE | LEAN_BAND | LEAN_STRAIGHT) : 0u) |
         (p->stage == GPU_MESH && (p->flags & GPU_F_QUAD_MESH) ? (unsigned)LEAN_QUAD_MESH : 0u) |
         (p->stage == GPU_COMPUTE && (p->flags & GPU_F_PROVEN) ? (unsigned)kProvenForms : 0u) |
         (p->stage == GPU_PIXEL && (p->flags & GPU_F_PROVEN) ? (unsigned)kProvenPixelForms : 0u) |
         (p->stage == GPU_COMPUTE && (p->flags & GPU_F_ROUNDS) ? (unsigned)LEAN_ROUNDS : 0u) |
         (p->stage == GPU_COMPUTE && (p->forms & SHADER_FORM_ONCE) ? (unsigned)LEAN_ONCE : 0u) |
         (p->stage == GPU_COMPUTE && (p->forms & SHADER_FORM_OWN) ? (unsigned)LEAN_OWN : 0u) |
         (p->stage == GPU_COMPUTE && (p->flags & GPU_F_SOFT_F64) ? (unsigned)LEAN_F64 : 0u);
}
static inline unsigned dxLean(void) { return t_dx_lean; }

// Reads of a neighbour in the pixel quad (DPP, ds_swizzle; samples[0]: picture reads that find their own sharpness) whose value may never have been worked out there: something
// it is made of stands in a block that does not lie on every way to the read. Without LEAN_HELPERS that block is skipped when only a helper pixel wants it, and the covered pixel beside
// it reads what was in the register: broken (NaN) pixels at the edge of painted road lines, 03f39c0f440a2ce3, 27 Dec 2026. Programs with such reads belong into xn_helper_pixels.h.
unsigned gpuc2NeighbourGaps(const V2Func *fn, unsigned *samples) {
  unsigned gaps = 0;
  if (samples) *samples = 0;
  uint32_t *seen = (uint32_t *)calloc(fn->ninst + 1u, sizeof *seen), *todo = (uint32_t *)malloc((fn->ninst + 1u) * sizeof *todo), stamp = 0;
  uint8_t *over = (uint8_t *)malloc(fn->nblock + 1u);   // the blocks on every way to the read
  for (uint32_t i = 0; seen && todo && over && i < fn->ninst; i++) {
    const V2Inst *in = &fn->insts[i];
    if ((in->flags & V2_F_DEAD) || in->block >= fn->nblock || !fn->blocks[in->block].reachable || !in->nargs) continue;
    unsigned nargs = 1;
    int sample = 0;
    if (in->kind == V2_OP_LDS_OP) { if (in->aux1 != 1u) continue; }
    else if (in->kind == V2_OP_IMG_OP) {
      const char *nm = fn->c->op[in->aux0].i.row->name;
      if (!samples || strncmp(nm, "image_sample", 12) || strstr(nm, "_lz") || strstr(nm, "_d") || strstr(nm, "_cd") || (strstr(nm + 12, "_l") != NULL)) continue;
      sample = 1; nargs = in->nargs;
    } else if (in->kind != V2_OP_DPP) continue;
    memset(over, 0, fn->nblock + 1u);
    for (int32_t b = (int32_t)in->block, n = 0; b >= 0 && n <= (int32_t)fn->nblock; n++) { over[b] = 1; if (fn->blocks[b].idom == b) break; b = fn->blocks[b].idom; }
    uint32_t nt = 0; int gap = 0; stamp++;
    for (unsigned a = 0; a < nargs; a++) { const V2Val v = fn->args[in->arg_off + a]; if (v < fn->nval && fn->def_inst[v] < fn->ninst && seen[fn->def_inst[v]] != stamp) { seen[fn->def_inst[v]] = stamp; todo[nt++] = fn->def_inst[v]; } }
    while (nt && !gap) {
      const V2Inst *d = &fn->insts[todo[--nt]];
      if (d->kind == V2_OP_CONST || d->kind == V2_OP_PARAM) continue;   // there from the start, wherever they are written
      if (d->block < fn->nblock && !over[d->block]) { gap = 1; break; }
      for (unsigned a = 0; a < d->nargs; a++) {
        const V2Val v = fn->args[d->arg_off + a];
        if (v < fn->nval && fn->def_inst[v] < fn->ninst && seen[fn->def_inst[v]] != stamp) { seen[fn->def_inst[v]] = stamp; todo[nt++] = fn->def_inst[v]; }
      }
    }
    if (gap) { if (sample) ++*samples; else gaps++; }
  }
  free(seen); free(todo); free(over);
  return gaps;
}
static void dxFail(DxEmit *e, const char *fmt, ...) {
  if (e->failed) return;
  e->failed = 1;
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(e->why, sizeof e->why, fmt, ap);
  va_end(ap);
}

static DxType dxValType(const V2Func *fn, V2Val v) {
  if (v >= fn->nval) return DX_TY_I32;
  uint32_t di = fn->def_inst[v];
  if (di >= fn->ninst) return DX_TY_I32;
  switch (fn->insts[di].type) {
    case V2_T_BOOL: return DX_TY_I1;
    case V2_T_U64:  return DX_TY_I64;
    default:        return DX_TY_I32;
  }
}

static DxVal dxGetVal(DxEmit *e, V2Val v) {
  if (v >= e->fn->nval) return dxilConstI32(e->m, 0u);
  DxVal dv = e->vmap[v];
  if (dv == DX_VAL_NONE) {
    DxType ty = dxValType(e->fn, v);
    if (ty == DX_TY_I1) return dxilConstI1(e->m, false);
    if (ty == DX_TY_I64) return dxilConstI64(e->m, 0ull);
    return dxilConstI32(e->m, 0u);
  }
  return dv;
}

static int dxTryConstU32(const DxEmit *e, V2Val v, uint32_t *out) {
  for (int depth = 0; depth < 8 && v < e->fn->nval; depth++) {
    uint32_t di = e->fn->def_inst[v];
    if (di >= e->fn->ninst) return 0;
    const V2Inst *in = &e->fn->insts[di];
    if (in->kind == V2_OP_CONST) { *out = (uint32_t)in->imm64; return 1; }
    if ((in->kind == V2_OP_COPY || in->kind == V2_OP_BITCAST) && in->nargs >= 1u) {
      v = e->fn->args[in->arg_off];
      continue;
    }
    if (in->kind == V2_OP_VALU && in->aux0 < (uint32_t)V2_NVECTOR_ROWS && in->nargs >= 1u &&
        !strcmp(v2VectorRows[in->aux0].name, "v_mov_b32") &&
        !((in->imm64 >> 12) & 1u) && !(in->flags & (V2_F_CLAMP | V2_F_OMOD_MASK)) &&
        !v2ModNeg(in->aux1, 0) && !v2ModAbs(in->aux1, 0) && !v2ModSext(in->aux1, 0) &&
        v2ModSel(in->aux1, 0) == 6) {
      v = e->fn->args[in->arg_off];
      continue;
    }
    return 0;
  }
  return 0;
}

static DxVal dxAsF32(DxEmit *e, DxVal i32v) {
  return dxilCast(e->m, DX_TY_FLOAT, DX_CAST_BITCAST, i32v);
}
static DxVal dxFromF32(DxEmit *e, DxVal f32v) {
  return dxilCast(e->m, DX_TY_I32, DX_CAST_BITCAST, f32v);
}
static DxVal dxCallUnaryF32(DxEmit *e, uint32_t op, DxVal f) {
  DxVal a[2] = { dxilConstI32(e->m, op), f };
  return dxilCall(e->m, DX_FN_UNARY_F32, a, 2u);
}
static DxVal dxCallUnaryBits(DxEmit *e, uint32_t op, DxVal x) {
  DxVal a[2] = { dxilConstI32(e->m, op), x };
  return dxilCall(e->m, DX_FN_UNARY_BITS_I32, a, 2u);
}
static DxVal dxCallBinF32(DxEmit *e, uint32_t op, DxVal x, DxVal y) {
  DxVal a[3] = { dxilConstI32(e->m, op), x, y };
  return dxilCall(e->m, DX_FN_BINARY_F32, a, 3u);
}
static DxVal dxCallBinI32(DxEmit *e, uint32_t op, DxVal x, DxVal y) {
  DxVal a[3] = { dxilConstI32(e->m, op), x, y };
  return dxilCall(e->m, DX_FN_BINARY_I32, a, 3u);
}
static DxVal dxCallTerF32(DxEmit *e, uint32_t op, DxVal x, DxVal y, DxVal z) {
  DxVal a[4] = { dxilConstI32(e->m, op), x, y, z };
  return dxilCall(e->m, DX_FN_TERTIARY_F32, a, 4u);
}
static DxVal dxCallTerI32(DxEmit *e, uint32_t op, DxVal x, DxVal y, DxVal z) {
  DxVal a[4] = { dxilConstI32(e->m, op), x, y, z };
  return dxilCall(e->m, DX_FN_TERTIARY_I32, a, 4u);
}
static DxVal dxI32ToHalf(DxEmit *e, DxVal v) {
  dxilAddSfi0(e->m, DX_SFI_NATIVE_16BIT);
  DxVal i16 = dxilCast(e->m, DX_TY_I16, DX_CAST_TRUNC, v);
  return dxilCast(e->m, DX_TY_HALF, DX_CAST_BITCAST, i16);
}
static DxVal dxHalfToI32(DxEmit *e, DxVal h) {
  dxilAddSfi0(e->m, DX_SFI_NATIVE_16BIT);
  DxVal i16 = dxilCast(e->m, DX_TY_I16, DX_CAST_BITCAST, h);
  return dxilCast(e->m, DX_TY_I32, DX_CAST_ZEXT, i16);
}
static DxVal dxCallUnaryF16(DxEmit *e, uint32_t op, DxVal h) {
  dxilAddSfi0(e->m, DX_SFI_NATIVE_16BIT);
  DxVal a[2] = { dxilConstI32(e->m, op), h };
  return dxilCall(e->m, DX_FN_UNARY_F16, a, 2u);
}
static DxVal dxCallBinF16(DxEmit *e, uint32_t op, DxVal x, DxVal y) {
  dxilAddSfi0(e->m, DX_SFI_NATIVE_16BIT);
  DxVal a[3] = { dxilConstI32(e->m, op), x, y };
  return dxilCall(e->m, DX_FN_BINARY_F16, a, 3u);
}
static DxVal dxCallTerF16(DxEmit *e, uint32_t op, DxVal x, DxVal y, DxVal z) {
  dxilAddSfi0(e->m, DX_SFI_NATIVE_16BIT);
  DxVal a[4] = { dxilConstI32(e->m, op), x, y, z };
  return dxilCall(e->m, DX_FN_TERTIARY_F16, a, 4u);
}
static DxVal dxApplyHalfInMods(DxEmit *e, DxVal h, int abs_, int neg) {
  if (abs_) h = dxCallUnaryF16(e, DXOP_FABS, h);
  if (neg)  h = dxilBinop(e->m, DX_TY_HALF, DX_BIN_SUB, dxilConstF16Bits(e->m, 0x8000u), h, 0u);
  return h;
}
static DxVal dxApplyHalfOutMods(DxEmit *e, DxVal h, uint16_t flags) {
  if (flags & V2_F_CLAMP) h = dxCallUnaryF16(e, DXOP_SATURATE, h);
  return h;
}

static void dxSetMultiRes(DxEmit *e, V2Val v, const DxVal *parts, uint8_t n) {
  if (v >= e->fn->nval || !n) return;
  if (n > 64u) { dxFail(e, "result count"); return; }
  e->vmap[v] = parts[0];
  if (n <= 1u) return;
  if (e->nmres == e->cap_mres) {
    uint32_t nc = e->cap_mres ? e->cap_mres * 2u : 64u;
    MultiRes *p = (MultiRes *)realloc(e->mres, (size_t)nc * sizeof *p);
    if (!p) { dxFail(e, "oom mres"); return; }
    e->mres = p; e->cap_mres = nc;
  }
  uint32_t id = e->nmres++;
  e->mres[id].nparts = n;
  for (uint8_t k = 0; k < n; k++) e->mres[id].parts[k] = parts[k];
  e->mres_idx[v] = (int32_t)id;
}

static uint32_t dxResPropsKind(uint8_t bind_kind, uint8_t dim) {
  if (bind_kind == DX_BIND_CB || bind_kind == DX_BIND_USER_CB) return DXRK_CBUFFER;
  if (bind_kind == DX_BIND_RAW_SRV || bind_kind == DX_BIND_TYPED_SRV || bind_kind == DX_BIND_MESH_GRID ||
      bind_kind == DX_BIND_VS_BASES || bind_kind == DX_BIND_CB_RAW) return DXRK_RAWBUF;
  if (bind_kind == DX_BIND_RAW_UAV || bind_kind == DX_BIND_TYPED_UAV) return DXRK_RAWBUF | DXRK_F_UAV;
  uint32_t rk = DXRK_TEX2D;
  switch (dim) {
    case 0u: rk = DXRK_TEX1D; break;
    case 1u: rk = DXRK_TEX2D; break;
    case 2u: rk = DXRK_TEX3D; break;
    case 3u: rk = DXRK_TEXCUBEA; break;
    case 4u: rk = DXRK_TEX1DA; break;
    case 5u: rk = DXRK_TEX2DA; break;
    default: rk = DXRK_TEX2D; break;
  }
  if (bind_kind == DX_BIND_UAV) rk |= DXRK_F_UAV;
  return rk;
}

static uint32_t dxClsToDxct(uint8_t cls) {
  return cls == 1u ? DXCT_U32 : (cls == 2u ? DXCT_I32 : DXCT_F32);
}

// The kind of number a fact gives a texture without a plan slot (V2_RAW_VIEW): 0 float, 1 uint, 2 sint; -1: no fact.
static int dxRawViewFact(const DxEmit *e, uint16_t uw, uint32_t fbyte) {
  const int k = e->vp && e->vp->specialize == VARIANT_MSC_SLOT_CLASSES ? vproofLookupTb(e->vp, V2_RAW_VIEW, uw, fbyte) : -1;
  return k <= 2 ? k : -1;
}

// Allocate or reuse ResourceDescriptorHeap index (without emitting handle yet)
static uint32_t dxAllocResIdxEx(DxEmit *e, uint16_t bp_slot, uint16_t uw, uint32_t fbyte, uint8_t kind, uint8_t dim, uint8_t comp_cls) {
  uint32_t idx = UINT32_MAX;
  for (uint32_t i = 0; i < e->abi->n_res_heap; i++) {
    const DxilResEntry *re = &e->abi->res_heap[i];
    if (re->kind == kind && re->dim == dim &&
        ((bp_slot != 0xfffeu && re->bp_slot == bp_slot) ||
         (bp_slot == 0xfffeu && re->bp_slot == 0xfffeu && re->user_word == uw && re->first_byte == fbyte))) {
      idx = i;
      // R86-26: a DX_ATOM_U64 view is RWTexture2D<uint64_t> on MSC. Any other use of the same entry would annotate
      // the same heap slot with another element type: refuse the stage (it runs legacy) instead.
      if (kind == DX_BIND_UAV && (re->atomic_u32 == DX_ATOM_U64) != (e->alloc_atom64 != 0)) {
        dxFail(e, "img atomic64 shared view (res %u bp %u)", i, (unsigned)bp_slot); return UINT32_MAX;
      }
      // A slot with a fact keeps its kind; one without a plan slot, or whose fact was dropped (dxDropSampledInts), is open as in the general form.
      if (comp_cls == 3u && (!(e->vp && e->vp->specialize == VARIANT_MSC_SLOT_CLASSES) || bp_slot == 0xfffeu ||
                             vproofBit(e->open_view, bp_slot))) {
        e->abi->res_heap[idx].comp_ty = 3u;
      }
      break;
    }
  }
  if (idx == UINT32_MAX) {
    if (e->abi->n_res_heap >= DXIL_MAX_RES_HEAP) { dxFail(e, "res heap overflow"); return UINT32_MAX; }
    idx = e->abi->n_res_heap++;
    e->abi->res_heap[idx] = (DxilResEntry){
      .bp_slot = bp_slot, .user_word = uw, .first_byte = fbyte,
      .kind = kind, .dim = dim, .comp_ty = comp_cls, .atomic_u32 = 0u, .min_bytes = 0u
    };
    if (kind == DX_BIND_USER_CB) e->abi->user_cb_slot = idx;
  }
  if (kind == DX_BIND_UAV && !e->alloc_atom32 && !e->alloc_atom64) {
    e->uav_non_atom32[idx] = 1u;
    if (e->abi->res_heap[idx].atomic_u32 == DX_ATOM_U32_ONLY)
      e->abi->res_heap[idx].atomic_u32 = DX_ATOM_U32;
  }
  // Removing the user CB can renumber later resource indices. Key facts by BindPlan slot (or raw uw/off for typed buffers).
  if (e->vp && e->vp->specialize == VARIANT_MSC_SLOT_CLASSES) {
    if (bp_slot < VARIANT_MAX_SLOTS && (kind == DX_BIND_SRV || kind == DX_BIND_UAV)) {
      if (vproofBit(e->vp->uint_view_mask, bp_slot)) e->abi->res_heap[idx].comp_ty = 1u;
      else if (vproofBit(e->vp->sint_view_mask, bp_slot)) e->abi->res_heap[idx].comp_ty = 2u;
      else if (vproofBit(e->vp->float_view_mask, bp_slot)) e->abi->res_heap[idx].comp_ty = 0u;
      if (kind == DX_BIND_SRV && e->fn->stat_mulleg_in > 0u &&
          !(shaderGpucR69OffMask() & V2_R69_MUL_LEGACY_EXT)) {
        if (vproofBit(e->vp->unorm_view_mask, bp_slot)) e->abi->res_heap[idx].atomic_u32 = DX_SRV_NORM_UNORM;
        else if (vproofBit(e->vp->snorm_view_mask, bp_slot)) e->abi->res_heap[idx].atomic_u32 = DX_SRV_NORM_SNORM;
      }
    } else if (bp_slot == 0xfffeu && (kind == DX_BIND_SRV || kind == DX_BIND_UAV)) {
      const int rk = dxRawViewFact(e, uw, fbyte);
      if (rk >= 0 && (e->abi->res_heap[idx].comp_ty == 3u || e->abi->res_heap[idx].min_bytes)) {
        e->abi->res_heap[idx].comp_ty = (uint8_t)rk;
        e->abi->res_heap[idx].min_bytes = DX_VIEW_BY_FACT;
      }
    } else if (kind == DX_BIND_TYPED_SRV || kind == DX_BIND_TYPED_UAV) {
      int sm = vproofLookupTb(e->vp, bp_slot, uw, fbyte);
      if (sm >= 0 && sm < 255 && dxTypedFixed(dim, (uint8_t)(sm + 1))) e->abi->res_heap[idx].atomic_u32 = (uint8_t)(sm + 1u);
    }
  } else if (e->vp && idx < 64u && (kind == DX_BIND_SRV || kind == DX_BIND_UAV) && e->abi->res_heap[idx].comp_ty != 3u) {
    if ((e->vp->msc_uint_mask >> idx) & 1ull) e->abi->res_heap[idx].comp_ty = 1u;
    else if ((e->vp->msc_sint_mask >> idx) & 1ull) e->abi->res_heap[idx].comp_ty = 2u;
    else if ((e->vp->msc_float_mask >> idx) & 1ull) e->abi->res_heap[idx].comp_ty = 0u;
  }
  return idx;
}


static DxVal dxGetUserWord(DxEmit *e, uint32_t dword_idx);

static DxVal dxGetStaticResBase(DxEmit *e) {
  if (e->static_res_base == DX_VAL_NONE) e->static_res_base = dxGetUserWord(e, 107u);
  return e->static_res_base;
}
static DxVal dxGetStaticTypedHandle(DxEmit *e, uint32_t ridx, uint8_t bind_kind, uint8_t dim, uint8_t comp_cls) {
  DxVal hidx = e->uses_global_heap
               ? dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, dxGetStaticResBase(e), dxilConstI32(e->m, ridx), 0u)
               : dxilConstI32(e->m, ridx);
  DxVal ch_args[4] = { dxilConstI32(e->m, DXOP_CREATE_HANDLE_HEAP), hidx, dxilConstI1(e->m, false), dxilConstI1(e->m, false) };
  DxVal h = dxilCall(e->m, DX_FN_CREATE_HANDLE_HEAP, ch_args, 4u);
  uint32_t w0 = dxResPropsKind(bind_kind, dim);
  DxVal ah_args[3] = { dxilConstI32(e->m, DXOP_ANNOTATE_HANDLE), h, dxilConstResProps(e->m, w0, dxClsToDxct(comp_cls)) };
  return dxilCall(e->m, DX_FN_ANNOTATE_HANDLE, ah_args, 3u);
}
static DxVal dxGetStaticDynIdxTypedHandle(DxEmit *e, DxVal ridx_v, uint8_t bind_kind, uint8_t dim, uint8_t comp_cls) {
  DxVal hidx = e->uses_global_heap
               ? dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, dxGetStaticResBase(e), ridx_v, 0u)
               : ridx_v;
  DxVal ch_args[4] = { dxilConstI32(e->m, DXOP_CREATE_HANDLE_HEAP), hidx, dxilConstI1(e->m, false), dxilConstI1(e->m, false) };
  DxVal h = dxilCall(e->m, DX_FN_CREATE_HANDLE_HEAP, ch_args, 4u);
  uint32_t w0 = dxResPropsKind(bind_kind, dim);
  DxVal ah_args[3] = { dxilConstI32(e->m, DXOP_ANNOTATE_HANDLE), h, dxilConstResProps(e->m, w0, dxClsToDxct(comp_cls)) };
  return dxilCall(e->m, DX_FN_ANNOTATE_HANDLE, ah_args, 3u);
}
static DxVal dxGetStaticSampBase(DxEmit *e) {
  if (e->static_samp_base == DX_VAL_NONE) e->static_samp_base = dxGetUserWord(e, 108u);
  return e->static_samp_base;
}
static DxVal dxGetViewRows(DxEmit *e) {
  if (e->view_rows_v == DX_VAL_NONE) e->view_rows_v = dxGetUserWord(e, 109u);
  return e->view_rows_v;
}
static DxVal dxGetSampRows(DxEmit *e) {
  if (e->samp_rows_v == DX_VAL_NONE) e->samp_rows_v = dxGetUserWord(e, 110u);
  return e->samp_rows_v;
}
static DxVal dxGetAddrHi0(DxEmit *e) {
  if (e->addr_hi0_v == DX_VAL_NONE) e->addr_hi0_v = dxGetUserWord(e, 111u);
  return e->addr_hi0_v;
}
static DxVal dxGetAddrHi1(DxEmit *e) {
  if (e->addr_hi1_v == DX_VAL_NONE) e->addr_hi1_v = dxGetUserWord(e, 112u);
  return e->addr_hi1_v;
}
static DxVal dxGetSampLo(DxEmit *e) {
  if (e->samp_lo_v == DX_VAL_NONE) e->samp_lo_v = dxGetUserWord(e, 113u);
  return e->samp_lo_v;
}
static DxVal dxGetBandBase(DxEmit *e) {
  if (e->band_base_v != DX_VAL_NONE) return e->band_base_v;
  DxVal vr = dxGetViewRows(e);
  uint32_t saved_bb = dxilCurBlock(e->m);
  dxilSetBlock(e->m, e->prologue_bb);
  e->band_base_v = dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, vr, dxilConstI32(e->m, 1u), 0u);
  dxilSetBlock(e->m, saved_bb);
  return e->band_base_v;
}
static DxVal dxGetHasSamp(DxEmit *e) {
  if (e->has_samp_v != DX_VAL_NONE) return e->has_samp_v;
  DxVal hi1 = dxGetAddrHi1(e), slo = dxGetSampLo(e);
  uint32_t saved_bb = dxilCurBlock(e->m);
  dxilSetBlock(e->m, e->prologue_bb);
  DxVal c0 = dxilConstI32(e->m, 0u);
  e->has_samp_v = dxilBinop(e->m, DX_TY_I1, DX_BIN_AND,
                            dxilCmp(e->m, DX_ICMP_NE, hi1, c0),
                            dxilCmp(e->m, DX_ICMP_NE, slo, c0), 0u);
  dxilSetBlock(e->m, saved_bb);
  return e->has_samp_v;
}
static DxVal dxGetAddrHi0Sh(DxEmit *e) {
  if (e->hi0_sh_v != DX_VAL_NONE) return e->hi0_sh_v;
  dxilAddSfi0(e->m, DX_SFI_INT64_OPS);
  DxVal hi0 = dxGetAddrHi0(e);
  uint32_t saved_bb = dxilCurBlock(e->m);
  dxilSetBlock(e->m, e->prologue_bb);
  DxVal sh = dxilBinop(e->m, DX_TY_I64, DX_BIN_SHL, dxilCast(e->m, DX_TY_I64, DX_CAST_ZEXT, hi0), dxilConstI64(e->m, 32ull), 0u);
  e->hi0_sh_v = dxilBinop(e->m, DX_TY_I64, DX_BIN_AND, sh, dxilConstI64(e->m, 0xff00000000ull), 0u);
  dxilSetBlock(e->m, saved_bb);
  return e->hi0_sh_v;
}
static DxVal dxGetAddrHi1Sh(DxEmit *e) {
  if (e->hi1_sh_v != DX_VAL_NONE) return e->hi1_sh_v;
  dxilAddSfi0(e->m, DX_SFI_INT64_OPS);
  DxVal hi1 = dxGetAddrHi1(e);
  uint32_t saved_bb = dxilCurBlock(e->m);
  dxilSetBlock(e->m, e->prologue_bb);
  DxVal sh = dxilBinop(e->m, DX_TY_I64, DX_BIN_SHL, dxilCast(e->m, DX_TY_I64, DX_CAST_ZEXT, hi1), dxilConstI64(e->m, 32ull), 0u);
  e->hi1_sh_v = dxilBinop(e->m, DX_TY_I64, DX_BIN_AND, sh, dxilConstI64(e->m, 0xff00000000ull), 0u);
  dxilSetBlock(e->m, saved_bb);
  return e->hi1_sh_v;
}
static DxVal dxGetDummyBase(DxEmit *e) {
  if (e->dummy_base_v == DX_VAL_NONE) e->dummy_base_v = dxGetUserWord(e, 114u);
  return e->dummy_base_v;
}
static DxVal dxGetViewsMetaH(DxEmit *e) {
  if (e->views_meta_h != DX_VAL_NONE) return e->views_meta_h;
  DxVal midx = dxGetUserWord(e, 115u);
  uint32_t saved_bb = dxilCurBlock(e->m);
  dxilSetBlock(e->m, e->prologue_bb);
  DxVal ch_args[4] = { dxilConstI32(e->m, DXOP_CREATE_HANDLE_HEAP), midx, dxilConstI1(e->m, false), dxilConstI1(e->m, false) };
  DxVal h = dxilCall(e->m, DX_FN_CREATE_HANDLE_HEAP, ch_args, 4u);
  DxVal ah_args[3] = { dxilConstI32(e->m, DXOP_ANNOTATE_HANDLE), h, dxilConstResProps(e->m, DXRK_RAWBUF, 0u) };
  h = dxilCall(e->m, DX_FN_ANNOTATE_HANDLE, ah_args, 3u);
  dxilSetBlock(e->m, saved_bb);
  e->views_meta_h = h;
  return h;
}
static DxVal dxGetUavDirtyH(DxEmit *e) {
  if (e->uav_dirty_h != DX_VAL_NONE) return e->uav_dirty_h;
  DxVal didx = dxGetUserWord(e, 116u);
  uint32_t saved_bb = dxilCurBlock(e->m);
  dxilSetBlock(e->m, e->prologue_bb);
  DxVal ch_args[4] = { dxilConstI32(e->m, DXOP_CREATE_HANDLE_HEAP), didx, dxilConstI1(e->m, false), dxilConstI1(e->m, false) };
  DxVal h = dxilCall(e->m, DX_FN_CREATE_HANDLE_HEAP, ch_args, 4u);
  DxVal ah_args[3] = { dxilConstI32(e->m, DXOP_ANNOTATE_HANDLE), h, dxilConstResProps(e->m, DXRK_RAWBUF | DXRK_F_UAV, 0u) };
  h = dxilCall(e->m, DX_FN_ANNOTATE_HANDLE, ah_args, 3u);
  dxilSetBlock(e->m, saved_bb);
  e->uav_dirty_h = h;
  return h;
}

// Allocate or reuse ResourceDescriptorHeap entry and emit handle locally in current BB
// (cached per basic block so 64-bit res_heap pointers don't overflow AGX's 512B uniform file).
// Synthetic global handles (USER_CB, MESH_GRID, VS_BASES) stay in prologue_bb for prologue uses.
static DxVal dxGetResHandleEx(DxEmit *e, uint16_t bp_slot, uint16_t uw, uint32_t fbyte, uint8_t kind, uint8_t dim, uint8_t comp_cls) {
  uint32_t idx = dxAllocResIdxEx(e, bp_slot, uw, fbyte, kind, dim, comp_cls);
  if (idx == UINT32_MAX) return DX_VAL_NONE;
  int pin_prologue = (kind == DX_BIND_USER_CB || kind == DX_BIND_MESH_GRID || kind == DX_BIND_VS_BASES) || (dxLean() & LEAN_HANDLE);
  uint32_t cur_bb = dxilCurBlock(e->m);
  uint32_t target_bb = pin_prologue ? e->prologue_bb : cur_bb;
  comp_cls = e->abi->res_heap[idx].comp_ty;
  if (e->res_handle[idx] != DX_VAL_NONE && e->res_handle_bb[idx] == target_bb &&
      (!(dxLean() & LEAN_HANDLE) || e->res_handle_cls[idx] == comp_cls)) return e->res_handle[idx];

  DxVal srb = e->uses_global_heap ? dxGetStaticResBase(e) : DX_VAL_NONE;
  if (pin_prologue) dxilSetBlock(e->m, e->prologue_bb);
  DxVal hidx = e->uses_global_heap
    ? (idx ? dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, srb, dxilConstI32(e->m, idx), 0u) : srb)
    : dxilConstI32(e->m, idx);
  DxVal ch_args[4] = {
    dxilConstI32(e->m, DXOP_CREATE_HANDLE_HEAP),
    hidx,
    dxilConstI1(e->m, false),
    dxilConstI1(e->m, false)
  };
  DxVal h = dxilCall(e->m, DX_FN_CREATE_HANDLE_HEAP, ch_args, 4u);
  uint32_t w0 = dxResPropsKind(kind, dim);
  uint32_t w1 = (kind == DX_BIND_SRV || kind == DX_BIND_UAV) ? dxClsToDxct(comp_cls) :
                (kind == DX_BIND_USER_CB) ? 4096u : 0u;
  DxVal ah_args[3] = {
    dxilConstI32(e->m, DXOP_ANNOTATE_HANDLE),
    h,
    dxilConstResProps(e->m, w0, w1)
  };
  h = dxilCall(e->m, DX_FN_ANNOTATE_HANDLE, ah_args, 3u);
  if (pin_prologue) dxilSetBlock(e->m, cur_bb);
  e->res_handle[idx] = h;
  e->res_handle_bb[idx] = target_bb;
  e->res_handle_cls[idx] = comp_cls;
  return h;
}

static DxVal dxGetResHandle(DxEmit *e, uint16_t bp_slot, uint8_t kind, uint8_t dim, uint8_t comp_cls) {
  return dxGetResHandleEx(e, bp_slot, 0xffffu, 0u, kind, dim, comp_cls);
}

static DxVal dxGetSampHandle(DxEmit *e, uint8_t kind, uint16_t bp_slot, const uint32_t w[4], uint8_t cmp) {
  uint32_t idx = UINT32_MAX;
  for (uint32_t i = 0; i < e->abi->n_samp_heap; i++) {
    const DxilSampEntry *se = &e->abi->samp_heap[i];
    if (se->kind != kind || se->cmp != cmp) continue;
    if (kind == DX_SBIND_SLOT && se->bp_slot == bp_slot) { idx = i; break; }
    if (kind == DX_SBIND_CONST && w && memcmp(se->w, w, 16u) == 0) { idx = i; break; }
  }
  if (idx == UINT32_MAX) {
    if (e->abi->n_samp_heap >= DXIL_MAX_SAMP_HEAP) { dxFail(e, "samp heap overflow"); return DX_VAL_NONE; }
    idx = e->abi->n_samp_heap++;
    DxilSampEntry *se = &e->abi->samp_heap[idx];
    memset(se, 0, sizeof *se);
    se->kind = kind; se->cmp = cmp; se->bp_slot = bp_slot;
    if (w) memcpy(se->w, w, 16u);
  }
  if (e->samp_handle[idx] != DX_VAL_NONE) return e->samp_handle[idx];

  dxilAddSfi0(e->m, DX_SFI_SAMP_HEAP_INDEXING);
  DxVal ssb = e->uses_global_heap ? dxGetStaticSampBase(e) : DX_VAL_NONE;
  uint32_t saved_bb = dxilCurBlock(e->m);
  dxilSetBlock(e->m, e->prologue_bb);
  DxVal hidx = e->uses_global_heap
    ? (idx ? dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, ssb, dxilConstI32(e->m, idx), 0u) : ssb)
    : dxilConstI32(e->m, idx);
  DxVal ch_args[4] = {
    dxilConstI32(e->m, DXOP_CREATE_HANDLE_HEAP),
    hidx,
    dxilConstI1(e->m, true),
    dxilConstI1(e->m, false)
  };
  DxVal h = dxilCall(e->m, DX_FN_CREATE_HANDLE_HEAP, ch_args, 4u);
  uint32_t w0 = DXRK_SAMPLER | (cmp ? DXRK_F_CMP_SAMP : 0u);
  DxVal ah_args[3] = {
    dxilConstI32(e->m, DXOP_ANNOTATE_HANDLE),
    h,
    dxilConstResProps(e->m, w0, 0u)
  };
  h = dxilCall(e->m, DX_FN_ANNOTATE_HANDLE, ah_args, 3u);
  dxilSetBlock(e->m, saved_bb);
  e->samp_handle[idx] = h;
  return h;
}

static DxVal dxGetUserWord(DxEmit *e, uint32_t dword_idx) {
  if (e->user_cb_handle == DX_VAL_NONE) {
    if (e->uses_global_heap) {
      uint32_t saved_bb = dxilCurBlock(e->m);
      dxilSetBlock(e->m, e->prologue_bb);
      DxVal rb = dxilConstResBind(e->m, 0u, 0u, 1u, 2u);
      DxVal ch_args[4] = { dxilConstI32(e->m, DXOP_CREATE_HANDLE_BINDING), rb, dxilConstI32(e->m, 0u), dxilConstI1(e->m, false) };
      DxVal h = dxilCall(e->m, DX_FN_CREATE_HANDLE_BINDING, ch_args, 4u);
      DxVal ah_args[3] = { dxilConstI32(e->m, DXOP_ANNOTATE_HANDLE), h, dxilConstResProps(e->m, DXRK_CBUFFER, 4096u) };
      e->user_cb_handle = dxilCall(e->m, DX_FN_ANNOTATE_HANDLE, ah_args, 3u);
      dxilSetBlock(e->m, saved_bb);
    } else {
      e->user_cb_handle = dxGetResHandle(e, 0xffffu, DX_BIND_USER_CB, 0u, 0u);
    }
  }
  uint32_t saved_bb = dxilCurBlock(e->m);
  dxilSetBlock(e->m, e->prologue_bb);
  DxVal a[3] = { dxilConstI32(e->m, DXOP_CB_LOAD_LEGACY), e->user_cb_handle, dxilConstI32(e->m, dword_idx >> 2) };
  DxVal cbr = dxilCall(e->m, DX_FN_CB_LOAD_I32, a, 3u);
  DxVal w = dxilExtract(e->m, DX_TY_I32, cbr, dword_idx & 3u);
  dxilSetBlock(e->m, saved_bb);
  return w;
}

static DxVal dxGetBufSize(DxEmit *e, uint32_t ridx) {
  if (ridx >= DXIL_MAX_RES_HEAP) return dxilConstI32(e->m, 0u);
  e->abi->flags |= DXIL_ABI_F_BUF_SIZES;
  if (e->buf_size_v[ridx] == DX_VAL_NONE) e->buf_size_v[ridx] = dxGetUserWord(e, 512u + ridx);
  return e->buf_size_v[ridx];
}

// 'off + bytes <= size', exact for every 32-bit off and size: off < max(size, bytes - 1) - (bytes - 1). The limit is made once, at the start.
static DxVal dxInRange(DxEmit *e, uint32_t ridx, DxVal off, unsigned bytes) {
  DxVal size = dxGetBufSize(e, ridx), lim = size;
  if (bytes > 1u) {
    uint32_t saved_bb = dxilCurBlock(e->m);
    dxilSetBlock(e->m, e->prologue_bb);
    DxVal k = dxilConstI32(e->m, bytes - 1u);
    lim = dxilBinop(e->m, DX_TY_I32, DX_BIN_SUB, dxCallBinI32(e, DXOP_UMAX, size, k), k, 0u);
    dxilSetBlock(e->m, saved_bb);
  }
  return dxilCmp(e->m, DX_ICMP_ULT, off, lim);
}

static DxVal dxGetGroupId(DxEmit *e, uint32_t axis) {
  if (e->gid[axis] != DX_VAL_NONE) return e->gid[axis];
  uint32_t saved_bb = dxilCurBlock(e->m);
  dxilSetBlock(e->m, e->prologue_bb);
  DxVal a[2] = { dxilConstI32(e->m, DXOP_GROUP_ID), dxilConstI32(e->m, axis) };
  DxVal g = dxilCall(e->m, DX_FN_GROUP_ID, a, 2u);
  dxilSetBlock(e->m, saved_bb);
  e->gid[axis] = g;
  return g;
}

// GPU_F_GROUP_LIST (include/xn_group_list.h): which 0: the group's number, 1: the emitter, 2: the mesh record. The list's address stands in the two group base
// words, which no other compute program of this route reads; 0: no list. The read is made either way and the choice after it: without a list the entry
// bound here is this dispatch's own user words (msc_fill_dyn), and place 0 is read.
static DxVal dxGroupListWord(DxEmit *e, uint32_t which) {
  if (e->group_list[which] != DX_VAL_NONE) return e->group_list[which];
  DxilMod *m = e->m;
  DxVal own[3] = {dxGetGroupId(e, 0), dxGetUserWord(e, XN_GROUP_LIST_EM), dxGetUserWord(e, XN_GROUP_LIST_REC)};
  DxVal lo = dxGetUserWord(e, 104), hi = dxGetUserWord(e, 105);
  DxVal h = dxGetResHandle(e, 0xffffu, DX_BIND_MESH_GRID, 0, 0);
  uint32_t saved_bb = dxilCurBlock(m);
  dxilSetBlock(m, e->prologue_bb);
  DxVal zero = dxilConstI32(m, 0), on = dxilCmp(m, DX_ICMP_NE, dxilBinop(m, DX_TY_I32, DX_BIN_OR, lo, hi, 0), zero);
  DxVal at = dxilSelect(m, DX_TY_I32, on, dxilBinop(m, DX_TY_I32, DX_BIN_SHL, own[0], dxilConstI32(m, 3), 0), zero);
  DxVal a[] = {dxilConstI32(m, DXOP_RAW_BUF_LOAD), h, at, dxilConstUndef(m, DX_TY_I32), dxilConstI8(m, 3), dxilConstI32(m, 4)};
  DxVal r = dxilCall(m, DX_FN_RAW_BUF_LOAD_I32, a, 6u);
  DxVal w0 = dxilExtract(m, DX_TY_I32, r, 0), w1 = dxilExtract(m, DX_TY_I32, r, 1);
  DxVal got[3] = {dxilBinop(m, DX_TY_I32, DX_BIN_LSHR, w0, dxilConstI32(m, 16), 0), dxilBinop(m, DX_TY_I32, DX_BIN_AND, w0, dxilConstI32(m, 0xffff), 0), w1};
  for (int k = 0; k < 3; k++) e->group_list[k] = dxilSelect(m, DX_TY_I32, on, got[k], own[k]);
  dxilSetBlock(m, saved_bb);
  return e->group_list[which];
}
static inline int dxHasGroupList(const DxEmit *e) { return (e->fn->c->p->flags & GPU_F_GROUP_LIST) != 0; }

static DxVal dxGetTidInGroup(DxEmit *e, uint32_t axis) {
  if (e->tid[axis] != DX_VAL_NONE) return e->tid[axis];
  uint32_t saved_bb = dxilCurBlock(e->m);
  dxilSetBlock(e->m, e->prologue_bb);
  const gpuProgram *p = e->fn->c->p;
  unsigned g0 = p->group[0] ? p->group[0] : 1u;
  unsigned g1 = p->group[1] ? p->group[1] : 1u;
  unsigned g2 = p->group[2] ? p->group[2] : 1u;
  // All MSC compute shaders dispatch 1D (g0*g1*g2, 1, 1) so Apple Metal's hardware
  // thread_index_in_simdgroup (DXOP_WAVE_LANE_IDX) always matches flat_tid & 31u
  // (never 2D/3D Morton-swizzled out of sync with DXOP_FLAT_TID_IN_GROUP).
  if (e->flat_tid == DX_VAL_NONE) {
    DxVal fa[1] = { dxilConstI32(e->m, DXOP_FLAT_TID_IN_GROUP) };
    e->flat_tid = dxilCall(e->m, DX_FN_FLAT_TID_IN_GROUP, fa, 1u);
  }
  DxVal f = e->flat_tid;
  DxVal r;
  if (g1 == 1u && g2 == 1u) {
    r = (axis == 0u) ? f : dxilConstI32(e->m, 0u);
  } else if (e->fn->uses_quads && (g0 % 2u == 0u) && (g1 % 2u == 0u)) {
    if (axis == 0u) {
      DxVal q = dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, f, dxilConstI32(e->m, 2u), 0u);
      DxVal m = dxilBinop(e->m, DX_TY_I32, DX_BIN_UREM, q, dxilConstI32(e->m, g0 / 2u), 0u);
      DxVal hi = dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, m, dxilConstI32(e->m, 1u), 0u);
      DxVal lo = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, f, dxilConstI32(e->m, 1u), 0u);
      r = dxilBinop(e->m, DX_TY_I32, DX_BIN_OR, hi, lo, 0u);
    } else if (axis == 1u) {
      DxVal q = dxilBinop(e->m, DX_TY_I32, DX_BIN_UDIV, f, dxilConstI32(e->m, g0 * 2u), 0u);
      DxVal m = dxilBinop(e->m, DX_TY_I32, DX_BIN_UREM, q, dxilConstI32(e->m, g1 / 2u), 0u);
      DxVal hi = dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, m, dxilConstI32(e->m, 1u), 0u);
      DxVal lo = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND,
                           dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, f, dxilConstI32(e->m, 1u), 0u),
                           dxilConstI32(e->m, 1u), 0u);
      r = dxilBinop(e->m, DX_TY_I32, DX_BIN_OR, hi, lo, 0u);
    } else {
      r = (g2 > 1u) ? dxilBinop(e->m, DX_TY_I32, DX_BIN_UDIV, f, dxilConstI32(e->m, g0 * g1), 0u)
                    : dxilConstI32(e->m, 0u);
    }
  } else {
    if (axis == 0u) {
      r = (g0 > 1u) ? dxilBinop(e->m, DX_TY_I32, DX_BIN_UREM, f, dxilConstI32(e->m, g0), 0u)
                    : dxilConstI32(e->m, 0u);
    } else if (axis == 1u) {
      if (g1 > 1u) {
        DxVal q = (g0 > 1u) ? dxilBinop(e->m, DX_TY_I32, DX_BIN_UDIV, f, dxilConstI32(e->m, g0), 0u) : f;
        r = dxilBinop(e->m, DX_TY_I32, DX_BIN_UREM, q, dxilConstI32(e->m, g1), 0u);
      } else {
        r = dxilConstI32(e->m, 0u);
      }
    } else {
      r = (g2 > 1u) ? dxilBinop(e->m, DX_TY_I32, DX_BIN_UDIV, f, dxilConstI32(e->m, g0 * g1), 0u)
                    : dxilConstI32(e->m, 0u);
    }
  }
  dxilSetBlock(e->m, saved_bb);
  e->tid[axis] = r;
  return r;
}

static int dxIsConstZeroRec(const DxEmit *e, V2Val v, V2Val *vis, uint32_t *nvis) {
  const V2Func *fn = e->fn;
  if (v >= fn->nval) return 0;
  for (uint32_t i = 0; i < *nvis; i++) if (vis[i] == v) return 1;
  if (*nvis >= 64u) return 0;
  vis[(*nvis)++] = v;
  uint32_t c = 0u;
  if (dxTryConstU32(e, v, &c)) return c == 0u;
  uint32_t di = fn->def_inst[v];
  if (di >= fn->ninst) return 0;
  const V2Inst *in = &fn->insts[di];
  if (in->kind == V2_OP_PHI && in->nargs > 0u) {
    for (uint32_t k = 0; k < in->nargs; k++)
      if (!dxIsConstZeroRec(e, fn->args[in->arg_off + k], vis, nvis)) return 0;
    return 1;
  }
  return 0;
}

static int dxResolveUserPtrRec(const DxEmit *e, V2Val v, V2Val *vis, uint32_t *nvis,
                               int *have, uint16_t *out_uw, int64_t *out_off) {
  const V2Func *fn = e->fn;
  if (v >= fn->nval) return 0;
  for (uint32_t i = 0; i < *nvis; i++) if (vis[i] == v) return 1;
  if (*nvis >= 64u) return 0;
  vis[(*nvis)++] = v;
  uint32_t p = fn->val_prov[v];
  if (p && p < fn->nprov) {
    const V2Prov *pr = &fn->provs[p];
    uint16_t uw = 0xffffu;
    int64_t off = 0;
    if (pr->kind == V2_PROV_USER_PTR) {
      uw = pr->slot; off = pr->const_off;
    } else if (pr->kind == V2_PROV_ADDR_OFF && pr->dyn_val == V2_VAL_NONE && pr->base_prov < fn->nprov &&
               fn->provs[pr->base_prov].kind == V2_PROV_USER_PTR) {
      uw = fn->provs[pr->base_prov].slot; off = pr->const_off + fn->provs[pr->base_prov].const_off;
    }
    if (uw != 0xffffu) {
      if (!*have) { *have = 1; *out_uw = uw; *out_off = off; return 1; }
      return (*out_uw == uw && *out_off == off) ? 1 : 0;
    }
  }
  uint32_t di = fn->def_inst[v];
  if (di >= fn->ninst) return 0;
  const V2Inst *in = &fn->insts[di];
  if (in->kind == V2_OP_COPY || in->kind == V2_OP_BITCAST)
    return in->nargs >= 1u ? dxResolveUserPtrRec(e, fn->args[in->arg_off], vis, nvis, have, out_uw, out_off) : 0;
  if (in->kind == V2_OP_PHI && in->nargs > 0u) {
    for (uint32_t k = 0; k < in->nargs; k++)
      if (!dxResolveUserPtrRec(e, fn->args[in->arg_off + k], vis, nvis, have, out_uw, out_off)) return 0;
    return 1;
  }
  return 0;
}

// Resolve a static (user_word, byte_off) for an SMEM_LOAD or WB_LOAD of a descriptor table entry,
// tracing through COPY/BITCAST/PHI cycles. Returns 1 iff ALL non-cycle leaves share the same (uw, boff).
static int dxResolveSmemStaticRec(const DxEmit *e, V2Val v, V2Val *vis, uint32_t *nvis,
                                  int *have_leaf, uint16_t *out_uw, uint32_t *out_boff) {
  const V2Func *fn = e->fn;
  if (v >= fn->nval) return 0;
  for (uint32_t i = 0; i < *nvis; i++) if (vis[i] == v) return 1; // cycle back-edge
  if (*nvis >= 64u) return 0;
  vis[(*nvis)++] = v;
  uint32_t di = fn->def_inst[v];
  if (di >= fn->ninst) return 0;
  const V2Inst *in = &fn->insts[di];
  if (in->kind == V2_OP_COPY || in->kind == V2_OP_BITCAST || (in->kind == V2_OP_RESULT_PART && in->aux0 == 0u)) {
    return (in->nargs >= 1u) ? dxResolveSmemStaticRec(e, fn->args[in->arg_off], vis, nvis, have_leaf, out_uw, out_boff) : 0;
  }
  if (in->kind == V2_OP_PHI) {
    if (in->nargs == 0u) return 0;
    for (uint32_t k = 0; k < in->nargs; k++) {
      if (!dxResolveSmemStaticRec(e, fn->args[in->arg_off + k], vis, nvis, have_leaf, out_uw, out_boff)) return 0;
    }
    return 1;
  }
  V2Val base_v = V2_VAL_NONE, hi_v = V2_VAL_NONE, dyn_v = V2_VAL_NONE;
  int has_dyn = 0;
  if (in->kind == V2_OP_SMEM_LOAD && in->nargs >= 2u) {
    base_v = fn->args[in->arg_off];
    hi_v   = fn->args[in->arg_off + 1u];
    has_dyn = (in->aux1 == 0u);
    if (has_dyn) { if (in->nargs < 3u) return 0; dyn_v = fn->args[in->arg_off + 2u]; }
  } else if (in->kind == V2_OP_WB_LOAD && in->nargs >= 1u) {
    V2Val wbv = fn->args[in->arg_off];
    if (wbv >= fn->nval || fn->def_inst[wbv] >= fn->ninst) return 0;
    const V2Inst *wbi = &fn->insts[fn->def_inst[wbv]];
    if (wbi->kind != V2_OP_LOAD_WB || wbi->nargs < 2u) return 0;
    base_v = fn->args[wbi->arg_off];
    hi_v   = fn->args[wbi->arg_off + 1u];
    has_dyn = (in->aux1 == 0u);
    if (has_dyn) { if (in->nargs < 2u) return 0; dyn_v = fn->args[in->arg_off + 1u]; }
  } else {
    return 0;
  }
  V2Val zvis[64]; uint32_t nzvis = 0u;
  if (!dxIsConstZeroRec(e, hi_v, zvis, &nzvis)) return 0;
  V2Val uvis[64]; uint32_t nuvis = 0u; int uhave = 0;
  uint16_t uw = 0xffffu; int64_t base_off = 0;
  if (!dxResolveUserPtrRec(e, base_v, uvis, &nuvis, &uhave, &uw, &base_off) || !uhave) return 0;
  int64_t off = (int64_t)in->imm64 + base_off;
  if (has_dyn) {
    uint32_t c_off = 0u;
    if (!dxTryConstU32(e, dyn_v, &c_off)) return 0;
    off += (int64_t)c_off;
  }
  if (off < 0) return 0;
  uint32_t boff = (uint32_t)(off & ~3ll);
  if (!*have_leaf) {
    *have_leaf = 1; *out_uw = uw; *out_boff = boff;
    return 1;
  }
  return (*out_uw == uw && *out_boff == boff) ? 1 : 0;
}

static uint32_t dxFindBpSlotOrRawForSmem(const DxEmit *e, V2Val v, uint16_t want_cls,
                                         uint16_t *out_uw, uint32_t *out_boff) {
  V2Val vis[64];
  uint32_t nvis = 0u;
  int have = 0;
  uint16_t uw = 0xffffu;
  uint32_t boff = 0u;
  if (!dxResolveSmemStaticRec(e, v, vis, &nvis, &have, &uw, &boff) || !have) return UINT32_MAX;
  for (uint32_t u = 0; u < e->bp->nuses; u++) {
    const BindUse *bu = &e->bp->uses[u];
    if (bu->slot != UINT32_MAX && bu->user_word == uw && bu->first_byte == boff &&
        (want_cls == 0u || bu->opcode_class == want_cls))
      return bu->slot;
  }
  if (out_uw && out_boff) {
    *out_uw = uw; *out_boff = boff;
    return 0xfffeu;
  }
  return UINT32_MAX;
}

static uint32_t dxFindBpSlotForSmem(const DxEmit *e, V2Val v, uint16_t want_cls) {
  uint32_t s = dxFindBpSlotOrRawForSmem(e, v, want_cls, NULL, NULL);
  return (s < e->bp->nslots) ? s : UINT32_MAX;
}

// Apply V2 operand modifiers (SDWA sel, sext, abs, neg) to an i32 DxVal
static DxVal dxModOp(DxEmit *e, V2Val v, char tc, int neg, int abs_, int sext, int sel) {
  DxVal x = dxGetVal(e, v);
  if (tc == 'h' || tc == 'w' || tc == 's') {
    if (sel == 5) {
      x = dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, x, dxilConstI32(e->m, 16u), 0u);
    } else if (sel >= 0 && sel < 4) {
      if (sel > 0) x = dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, x, dxilConstI32(e->m, (uint32_t)sel * 8u), 0u);
      if (sext) {
        x = dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, x, dxilConstI32(e->m, 24u), 0u);
        x = dxilBinop(e->m, DX_TY_I32, DX_BIN_ASHR, x, dxilConstI32(e->m, 24u), 0u);
      } else {
        x = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, x, dxilConstI32(e->m, 0xffu), 0u);
      }
    }
    x = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, x, dxilConstI32(e->m, 0xffffu), 0u);
    if (abs_) x = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, x, dxilConstI32(e->m, 0x7fffu), 0u);
    if (neg)  x = dxilBinop(e->m, DX_TY_I32, DX_BIN_XOR, x, dxilConstI32(e->m, 0x8000u), 0u);
    if (tc == 's') {
      x = dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, x, dxilConstI32(e->m, 16u), 0u);
      x = dxilBinop(e->m, DX_TY_I32, DX_BIN_ASHR, x, dxilConstI32(e->m, 16u), 0u);
    }
    return x;
  }
  if (sel != 6 && sel >= 0 && sel <= 5) {
    if (sel <= 3) {
      if (sel > 0) x = dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, x, dxilConstI32(e->m, (uint32_t)sel * 8u), 0u);
      if (sext) {
        x = dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, x, dxilConstI32(e->m, 24u), 0u);
        x = dxilBinop(e->m, DX_TY_I32, DX_BIN_ASHR, x, dxilConstI32(e->m, 24u), 0u);
      } else {
        x = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, x, dxilConstI32(e->m, 0xffu), 0u);
      }
    } else {
      if (sel == 5) x = dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, x, dxilConstI32(e->m, 16u), 0u);
      if (sext) {
        x = dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, x, dxilConstI32(e->m, 16u), 0u);
        x = dxilBinop(e->m, DX_TY_I32, DX_BIN_ASHR, x, dxilConstI32(e->m, 16u), 0u);
      } else {
        x = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, x, dxilConstI32(e->m, 0xffffu), 0u);
      }
    }
  }
  if (tc == 'f') {
    if (abs_) x = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, x, dxilConstI32(e->m, 0x7fffffffu), 0u);
    if (neg)  x = dxilBinop(e->m, DX_TY_I32, DX_BIN_XOR, x, dxilConstI32(e->m, 0x80000000u), 0u);
    return dxAsF32(e, x);
  }
  if (tc == 'b' || tc == 'u' || tc == 'i') {
    if (abs_) x = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, x, dxilConstI32(e->m, 0x7fffffffu), 0u);
    if (neg)  x = dxilBinop(e->m, DX_TY_I32, DX_BIN_XOR, x, dxilConstI32(e->m, 0x80000000u), 0u);
    return x;
  }
  return x;
}

static DxVal dxModHalfOp(DxEmit *e, V2Val v, int neg, int abs_, int sext, int sel) {
  DxVal x = dxGetVal(e, v);
  if (sel == 5) {
    x = dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, x, dxilConstI32(e->m, 16u), 0u);
  } else if (sel >= 0 && sel < 4) {
    if (sel > 0) x = dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, x, dxilConstI32(e->m, (uint32_t)sel * 8u), 0u);
    if (sext) {
      x = dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, x, dxilConstI32(e->m, 24u), 0u);
      x = dxilBinop(e->m, DX_TY_I32, DX_BIN_ASHR, x, dxilConstI32(e->m, 24u), 0u);
    } else {
      x = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, x, dxilConstI32(e->m, 0xffu), 0u);
    }
  }
  return dxApplyHalfInMods(e, dxI32ToHalf(e, x), abs_, neg);
}

static DxVal dxApplyFloatOutMods(DxEmit *e, DxVal f, uint16_t flags) {
  unsigned omod = (flags & V2_F_OMOD_MASK) >> V2_F_OMOD_SHIFT;
  if (omod == 1u)      f = dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_MUL, f, dxilConstF32(e->m, 2.0f), e->fp_fmf);
  else if (omod == 2u) f = dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_MUL, f, dxilConstF32(e->m, 4.0f), e->fp_fmf);
  else if (omod == 3u) f = dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_MUL, f, dxilConstF32(e->m, 0.5f), e->fp_fmf);
  if (flags & V2_F_CLAMP) f = dxCallUnaryF32(e, DXOP_SATURATE, f);
  return f;
}

// IEEE/GCN v_mul_legacy_f32: (a == 0 || b == 0) ? +0.0f : a * b, discharged via optMulLegacy ml (0..3)
static DxVal dxMulLegacyF32Ex(DxEmit *e, DxVal fa, DxVal fb, unsigned ml) {
  DxVal prod = dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_MUL, fa, fb, e->fp_fmf);
  if (ml == 1u || (dxLean() & LEAN_CEILING_ZERO)) return prod;
  DxVal fz = dxilConstF32(e->m, 0.0f);
  if (ml == 2u) return dxilSelect(e->m, DX_TY_FLOAT, dxilCmp(e->m, DX_FCMP_OEQ, fa, fz), fz, prod);
  if (ml == 3u) return dxilSelect(e->m, DX_TY_FLOAT, dxilCmp(e->m, DX_FCMP_OEQ, fb, fz), fz, prod);
  DxVal za = dxilCmp(e->m, DX_FCMP_OEQ, fa, fz);
  DxVal zb = dxilCmp(e->m, DX_FCMP_OEQ, fb, fz);
  if (dxLean() & LEAN_ZERO)
    return dxilSelect(e->m, DX_TY_FLOAT, za, fz, dxilSelect(e->m, DX_TY_FLOAT, zb, fz, prod));
  DxVal anyz = dxilBinop(e->m, DX_TY_I1, DX_BIN_OR, za, zb, 0u);
  return dxilSelect(e->m, DX_TY_FLOAT, anyz, fz, prod);
}
static DxVal dxMulLegacyF32(DxEmit *e, DxVal fa, DxVal fb) {
  return dxMulLegacyF32Ex(e, fa, fb, 0u);
}

#include "dxil_class.h"
#include "dxil_range.h"
static DxVal dxClassRanges(DxEmit *e, DxVal x, uint32_t mask) {
  const ClassPlan p = classPlan(mask & 0x3ffu);
  DxVal hit = DX_VAL_NONE;
  if (!p.n) return dxilConstI1(e->m, p.invert != 0u);
  if (p.strip) x = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, x, dxilConstI32(e->m, 0x7fffffffu), 0u);
  for (uint32_t i = 0; i < p.n; i++) {
    DxVal d = p.r[i].lo ? dxilBinop(e->m, DX_TY_I32, DX_BIN_SUB, x, dxilConstI32(e->m, p.r[i].lo), 0u) : x;
    DxVal c = dxilCmp(e->m, DX_ICMP_ULE, d, dxilConstI32(e->m, p.r[i].len));
    hit = i ? dxilBinop(e->m, DX_TY_I1, DX_BIN_OR, hit, c, 0u) : c;
  }
  return p.invert ? dxilBinop(e->m, DX_TY_I1, DX_BIN_XOR, hit, dxilConstI1(e->m, true), 0u) : hit;
}

// Exact AMD v_cmp_class_f32(bits, mask)
static DxVal dxCmpClassF32(DxEmit *e, DxVal xb, DxVal mask) {
  DxVal c0 = dxilConstI32(e->m, 0u), c1 = dxilConstI32(e->m, 1u);
  DxVal exp = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND,
                        dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, xb, dxilConstI32(e->m, 23u), 0u),
                        dxilConstI32(e->m, 0xffu), 0u);
  DxVal man = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, xb, dxilConstI32(e->m, 0x7fffffu), 0u);
  DxVal sgn = dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, xb, dxilConstI32(e->m, 31u), 0u);
  DxVal neg = dxilCmp(e->m, DX_ICMP_NE, sgn, c0);
  DxVal exp_255 = dxilCmp(e->m, DX_ICMP_EQ, exp, dxilConstI32(e->m, 0xffu));
  DxVal exp_0   = dxilCmp(e->m, DX_ICMP_EQ, exp, c0);
  DxVal man_0   = dxilCmp(e->m, DX_ICMP_EQ, man, c0);
  DxVal qbit    = dxilCmp(e->m, DX_ICMP_NE, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, man, dxilConstI32(e->m, 0x400000u), 0u), c0);

  // bit index in 0..9:
  // exp==255: man==0 ? (neg ? 2 : 9) : (qbit ? 1 : 0)
  // exp==0:   man==0 ? (neg ? 5 : 6) : (neg ? 4 : 7)
  // normal:   neg ? 3 : 8
  DxVal b_inf  = dxilSelect(e->m, DX_TY_I32, neg, dxilConstI32(e->m, 2u), dxilConstI32(e->m, 9u));
  DxVal b_nan  = dxilSelect(e->m, DX_TY_I32, qbit, c1, c0);
  DxVal b_255  = dxilSelect(e->m, DX_TY_I32, man_0, b_inf, b_nan);
  DxVal b_zero = dxilSelect(e->m, DX_TY_I32, neg, dxilConstI32(e->m, 5u), dxilConstI32(e->m, 6u));
  DxVal b_den  = dxilSelect(e->m, DX_TY_I32, neg, dxilConstI32(e->m, 4u), dxilConstI32(e->m, 7u));
  DxVal b_0    = dxilSelect(e->m, DX_TY_I32, man_0, b_zero, b_den);
  DxVal b_norm = dxilSelect(e->m, DX_TY_I32, neg, dxilConstI32(e->m, 3u), dxilConstI32(e->m, 8u));
  DxVal bidx   = dxilSelect(e->m, DX_TY_I32, exp_255, b_255, dxilSelect(e->m, DX_TY_I32, exp_0, b_0, b_norm));
  DxVal bit    = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, mask, bidx, 0u), c1, 0u);
  return dxilCmp(e->m, DX_ICMP_NE, bit, c0);
}

static DxVal dxEmitCmp(DxEmit *e, const V2Inst *in) {
  const V2Val *av = e->fn->args + in->arg_off;
  char tc = (char)(in->aux1 & 0xffu);
  uint32_t mods = in->aux1 >> 8;
  uint32_t op = in->aux0;
  if (op == V2_CMP_F) return dxilConstI1(e->m, false);
  if (op == V2_CMP_TRU) return dxilConstI1(e->m, true);
  if (op == V2_CMP_CLASS) {
    DxVal a0 = dxModOp(e, av[0], 'u', v2ModNeg(mods,0), v2ModAbs(mods,0), v2ModSext(mods,0), v2ModSel(mods,0));
    const V2Inst *k = &e->fn->insts[e->fn->def_inst[av[1]]];
    if ((dxLean() & LEAN_CLASS) && k->kind == V2_OP_CONST && !v2ModNeg(mods,1) && !v2ModAbs(mods,1) && !v2ModSext(mods,1) && v2ModSel(mods,1) == 6) return dxClassRanges(e, a0, (uint32_t)k->imm64);
    DxVal a1 = dxModOp(e, av[1], 'u', v2ModNeg(mods,1), v2ModAbs(mods,1), v2ModSext(mods,1), v2ModSel(mods,1));
    return dxCmpClassF32(e, a0, a1);
  }
  if (tc == 'f' || tc == 'h') {
    DxVal a0, a1;
    if (tc == 'h' && e->native_f16) {
      a0 = dxModHalfOp(e, av[0], v2ModNeg(mods,0), v2ModAbs(mods,0), v2ModSext(mods,0), v2ModSel(mods,0));
      a1 = dxModHalfOp(e, av[1], v2ModNeg(mods,1), v2ModAbs(mods,1), v2ModSext(mods,1), v2ModSel(mods,1));
    } else {
      a0 = dxModOp(e, av[0], tc, v2ModNeg(mods,0), v2ModAbs(mods,0), v2ModSext(mods,0), v2ModSel(mods,0));
      a1 = dxModOp(e, av[1], tc, v2ModNeg(mods,1), v2ModAbs(mods,1), v2ModSext(mods,1), v2ModSel(mods,1));
      if (tc == 'h') {
        DxVal f0[2] = { dxilConstI32(e->m, DXOP_F16_TO_F32), a0 };
        DxVal f1[2] = { dxilConstI32(e->m, DXOP_F16_TO_F32), a1 };
        a0 = dxilCall(e->m, DX_FN_F16_TO_F32, f0, 2u);
        a1 = dxilCall(e->m, DX_FN_F16_TO_F32, f1, 2u);
      }
    }
    switch (op) {
      case V2_CMP_LT:  return dxilCmp(e->m, DX_FCMP_OLT, a0, a1);
      case V2_CMP_EQ:  return dxilCmp(e->m, DX_FCMP_OEQ, a0, a1);
      case V2_CMP_LE:  return dxilCmp(e->m, DX_FCMP_OLE, a0, a1);
      case V2_CMP_GT:  return dxilCmp(e->m, DX_FCMP_OGT, a0, a1);
      case V2_CMP_GE:  return dxilCmp(e->m, DX_FCMP_OGE, a0, a1);
      case V2_CMP_LG:  return dxilCmp(e->m, DX_FCMP_ONE, a0, a1);
      case V2_CMP_O:   return dxilCmp(e->m, DX_FCMP_ORD, a0, a1);
      case V2_CMP_U:   return dxilCmp(e->m, DX_FCMP_UNO, a0, a1);
      case V2_CMP_NGE: return dxilCmp(e->m, DX_FCMP_ULT, a0, a1);
      case V2_CMP_NLG: return dxilCmp(e->m, DX_FCMP_UEQ, a0, a1);
      case V2_CMP_NGT: return dxilCmp(e->m, DX_FCMP_ULE, a0, a1);
      case V2_CMP_NLE: return dxilCmp(e->m, DX_FCMP_UGT, a0, a1);
      case V2_CMP_NEQ: return dxilCmp(e->m, DX_FCMP_UNE, a0, a1);
      case V2_CMP_NLT: return dxilCmp(e->m, DX_FCMP_UGE, a0, a1);
      case V2_CMP_NE:  return dxilCmp(e->m, DX_FCMP_UNE, a0, a1);
      default: dxFail(e, "cmp %c op %u", tc, op); return dxilConstI1(e->m, false);
    }
  }
  if (tc == 'u' || tc == 'i' || tc == 'U' || tc == 'I' || tc == 'w' || tc == 's') {
    int is_signed = (tc == 'i' || tc == 'I' || tc == 's');
    if (tc == 'U' || tc == 'I') dxilAddSfi0(e->m, DX_SFI_INT64_OPS);
    DxVal a0 = (tc == 'U' || tc == 'I') ? dxGetVal(e, av[0]) : dxModOp(e, av[0], tc, v2ModNeg(mods,0), v2ModAbs(mods,0), v2ModSext(mods,0), v2ModSel(mods,0));
    DxVal a1 = (tc == 'U' || tc == 'I') ? dxGetVal(e, av[1]) : dxModOp(e, av[1], tc, v2ModNeg(mods,1), v2ModAbs(mods,1), v2ModSext(mods,1), v2ModSel(mods,1));
    switch (op) {
      case V2_CMP_LT:  return dxilCmp(e->m, is_signed ? DX_ICMP_SLT : DX_ICMP_ULT, a0, a1);
      case V2_CMP_EQ:  return dxilCmp(e->m, DX_ICMP_EQ, a0, a1);
      case V2_CMP_LE:  return dxilCmp(e->m, is_signed ? DX_ICMP_SLE : DX_ICMP_ULE, a0, a1);
      case V2_CMP_GT:  return dxilCmp(e->m, is_signed ? DX_ICMP_SGT : DX_ICMP_UGT, a0, a1);
      case V2_CMP_GE:  return dxilCmp(e->m, is_signed ? DX_ICMP_SGE : DX_ICMP_UGE, a0, a1);
      case V2_CMP_LG:
      case V2_CMP_NE:
      case V2_CMP_NEQ: return dxilCmp(e->m, DX_ICMP_NE, a0, a1);
      default: dxFail(e, "cmp %c op %u", tc, op); return dxilConstI1(e->m, false);
    }
  }
  dxFail(e, "cmp unsupported type '%c'", tc);
  return dxilConstI1(e->m, false);
}

static DxVal dxEmitSalu(DxEmit *e, const V2Inst *in) {
  const V2Val *av = e->fn->args + in->arg_off;
  if ((in->aux0 >= V2_SSUB_AND32 && in->aux0 <= V2_SSUB_NOT32) ||
      (in->aux0 >= V2_SSUB_AND64 && in->aux0 <= V2_SSUB_NOT64)) {
    int is64 = (in->aux0 >= V2_SSUB_AND64);
    if (is64) dxilAddSfi0(e->m, DX_SFI_INT64_OPS);
    DxType ty = is64 ? DX_TY_I64 : DX_TY_I32;
    DxVal all1 = is64 ? dxilConstI64(e->m, ~0ull) : dxilConstI32(e->m, ~0u);
    unsigned sub = is64 ? (in->aux0 - V2_SSUB_AND64) : (in->aux0 - V2_SSUB_AND32);
    DxVal a = dxGetVal(e, av[0]);
    DxVal b = (sub == 8u) ? all1 : dxGetVal(e, av[1]);
    switch (sub) {
      case 0u: return dxilBinop(e->m, ty, DX_BIN_AND, a, b, 0u);
      case 1u: return dxilBinop(e->m, ty, DX_BIN_OR, a, b, 0u);
      case 2u: return dxilBinop(e->m, ty, DX_BIN_XOR, a, b, 0u);
      case 3u: return dxilBinop(e->m, ty, DX_BIN_AND, a, dxilBinop(e->m, ty, DX_BIN_XOR, b, all1, 0u), 0u);
      case 4u: return dxilBinop(e->m, ty, DX_BIN_OR, a, dxilBinop(e->m, ty, DX_BIN_XOR, b, all1, 0u), 0u);
      case 5u: return dxilBinop(e->m, ty, DX_BIN_XOR, dxilBinop(e->m, ty, DX_BIN_AND, a, b, 0u), all1, 0u);
      case 6u: return dxilBinop(e->m, ty, DX_BIN_XOR, dxilBinop(e->m, ty, DX_BIN_OR, a, b, 0u), all1, 0u);
      case 7u: return dxilBinop(e->m, ty, DX_BIN_XOR, dxilBinop(e->m, ty, DX_BIN_XOR, a, b, 0u), all1, 0u);
      case 8u: return dxilBinop(e->m, ty, DX_BIN_XOR, a, all1, 0u);
    }
  }
  if (in->aux0 >= (uint32_t)V2_NSCALAR_ROWS) { dxFail(e, "bad SALU %u", in->aux0); return dxilConstI32(e->m, 0u); }
  const V2ScalarRow *sr = &v2ScalarRows[in->aux0];
  const char *nm = sr->name;
  DxVal a = (in->nargs >= 1u) ? dxGetVal(e, av[0]) : dxilConstI32(e->m, 0u);
  DxVal b = (in->nargs >= 2u) ? dxGetVal(e, av[1]) : dxilConstI32(e->m, 0u);
  int want_scc = (in->aux1 == 1u || !sr->expr);

  // Pure scalar comparisons
  if (!strncmp(nm, "s_cmp_", 6) || !strncmp(nm, "s_cmpk_", 7)) {
    const char *p = nm + (nm[5] == '_' ? 6 : 7);
    int is_signed = (strstr(p, "_i32") != NULL);
    if (!strncmp(p, "eq_", 3)) return dxilCmp(e->m, DX_ICMP_EQ, a, b);
    if (!strncmp(p, "lg_", 3)) return dxilCmp(e->m, DX_ICMP_NE, a, b);
    if (!strncmp(p, "gt_", 3)) return dxilCmp(e->m, is_signed ? DX_ICMP_SGT : DX_ICMP_UGT, a, b);
    if (!strncmp(p, "ge_", 3)) return dxilCmp(e->m, is_signed ? DX_ICMP_SGE : DX_ICMP_UGE, a, b);
    if (!strncmp(p, "lt_", 3)) return dxilCmp(e->m, is_signed ? DX_ICMP_SLT : DX_ICMP_ULT, a, b);
    if (!strncmp(p, "le_", 3)) return dxilCmp(e->m, is_signed ? DX_ICMP_SLE : DX_ICMP_ULE, a, b);
  }
  if (!strcmp(nm, "s_bitcmp0_b32") || !strcmp(nm, "s_bitcmp1_b32")) {
    DxVal sh = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, b, dxilConstI32(e->m, 31u), 0u);
    DxVal bit = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, a, sh, 0u), dxilConstI32(e->m, 1u), 0u);
    return dxilCmp(e->m, nm[8] == '0' ? DX_ICMP_EQ : DX_ICMP_NE, bit, dxilConstI32(e->m, 0u));
  }

  // Value-producing scalar ALU
  DxVal res = DX_VAL_NONE;
  if (!strcmp(nm, "s_add_u32") || !strcmp(nm, "s_add_i32") || !strcmp(nm, "s_addk_i32")) {
    res = dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, a, b, 0u);
    if (want_scc) {
      DxVal r = (in->nargs >= 3u) ? dxGetVal(e, av[2]) : res;
      if (!strcmp(nm, "s_add_u32")) return dxilCmp(e->m, DX_ICMP_ULT, r, a);
      DxVal xr = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND,
                           dxilBinop(e->m, DX_TY_I32, DX_BIN_XOR, a, r, 0u),
                           dxilBinop(e->m, DX_TY_I32, DX_BIN_XOR, b, r, 0u), 0u);
      return dxilCmp(e->m, DX_ICMP_SLT, xr, dxilConstI32(e->m, 0u));
    }
    return res;
  }
  if (!strcmp(nm, "s_sub_u32") || !strcmp(nm, "s_sub_i32")) {
    res = dxilBinop(e->m, DX_TY_I32, DX_BIN_SUB, a, b, 0u);
    if (want_scc) {
      DxVal r = (in->nargs >= 3u) ? dxGetVal(e, av[2]) : res;
      if (!strcmp(nm, "s_sub_u32")) return dxilCmp(e->m, DX_ICMP_UGT, b, a);
      DxVal xr = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND,
                           dxilBinop(e->m, DX_TY_I32, DX_BIN_XOR, a, b, 0u),
                           dxilBinop(e->m, DX_TY_I32, DX_BIN_XOR, a, r, 0u), 0u);
      return dxilCmp(e->m, DX_ICMP_SLT, xr, dxilConstI32(e->m, 0u));
    }
    return res;
  }
  if (!strcmp(nm, "s_addc_u32") || !strcmp(nm, "s_subb_u32")) {
    DxVal cin = dxilCast(e->m, DX_TY_I32, DX_CAST_ZEXT, dxGetVal(e, av[2]));
    int is_add = (nm[2] == 'a');
    res = is_add ? dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, a, b, 0u), cin, 0u)
                 : dxilBinop(e->m, DX_TY_I32, DX_BIN_SUB, dxilBinop(e->m, DX_TY_I32, DX_BIN_SUB, a, b, 0u), cin, 0u);
    if (want_scc) {
      DxVal r = (in->nargs >= 4u) ? dxGetVal(e, av[3]) : res;
      DxVal c1 = is_add ? dxilCmp(e->m, DX_ICMP_ULT, r, a) : dxilCmp(e->m, DX_ICMP_UGT, b, a);
      DxVal c2 = dxilBinop(e->m, DX_TY_I1, DX_BIN_AND, dxGetVal(e, av[2]),
                           dxilCmp(e->m, DX_ICMP_EQ, is_add ? r : b, a), 0u);
      return dxilBinop(e->m, DX_TY_I1, DX_BIN_OR, c1, c2, 0u);
    }
    return res;
  }
  if (!strcmp(nm, "s_mul_i32") || !strcmp(nm, "s_mulk_i32"))
    return dxilBinop(e->m, DX_TY_I32, DX_BIN_MUL, a, b, 0u);
  if (!strcmp(nm, "s_min_i32")) { if (want_scc) return dxilCmp(e->m, DX_ICMP_SLT, a, b); return dxCallBinI32(e, DXOP_IMIN, a, b); }
  if (!strcmp(nm, "s_min_u32")) { if (want_scc) return dxilCmp(e->m, DX_ICMP_ULT, a, b); return dxCallBinI32(e, DXOP_UMIN, a, b); }
  if (!strcmp(nm, "s_max_i32")) { if (want_scc) return dxilCmp(e->m, DX_ICMP_SGT, a, b); return dxCallBinI32(e, DXOP_IMAX, a, b); }
  if (!strcmp(nm, "s_max_u32")) { if (want_scc) return dxilCmp(e->m, DX_ICMP_UGT, a, b); return dxCallBinI32(e, DXOP_UMAX, a, b); }
  if (!strcmp(nm, "s_lshl_b32") || !strcmp(nm, "s_lshr_b32") || !strcmp(nm, "s_ashr_i32")) {
    DxVal sh = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, b, dxilConstI32(e->m, 31u), 0u);
    uint32_t bo = !strcmp(nm, "s_lshl_b32") ? DX_BIN_SHL : !strcmp(nm, "s_lshr_b32") ? DX_BIN_LSHR : DX_BIN_ASHR;
    res = dxilBinop(e->m, DX_TY_I32, bo, a, sh, 0u);
    if (want_scc) return dxilCmp(e->m, DX_ICMP_NE, (in->nargs >= 3u) ? dxGetVal(e, av[2]) : res, dxilConstI32(e->m, 0u));
    return res;
  }
  if (!strncmp(nm, "s_lshl", 6) && strstr(nm, "_add_u32")) {
    uint32_t sh = (uint32_t)(nm[6] - '0');
    res = dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, a, dxilConstI32(e->m, sh), 0u), b, 0u);
    if (want_scc) {
      dxilAddSfi0(e->m, DX_SFI_INT64_OPS);
      DxVal a64 = dxilBinop(e->m, DX_TY_I64, DX_BIN_SHL, dxilCast(e->m, DX_TY_I64, DX_CAST_ZEXT, a), dxilConstI64(e->m, sh), 0u);
      DxVal s64 = dxilBinop(e->m, DX_TY_I64, DX_BIN_ADD, a64, dxilCast(e->m, DX_TY_I64, DX_CAST_ZEXT, b), 0u);
      return dxilCmp(e->m, DX_ICMP_NE, dxilBinop(e->m, DX_TY_I64, DX_BIN_LSHR, s64, dxilConstI64(e->m, 32ull), 0u), dxilConstI64(e->m, 0ull));
    }
    return res;
  }
  if (!strcmp(nm, "s_bfe_u32") || !strcmp(nm, "s_bfe_i32")) {
    DxVal off = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, b, dxilConstI32(e->m, 31u), 0u);
    DxVal wid = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, b, dxilConstI32(e->m, 16u), 0u), dxilConstI32(e->m, 127u), 0u);
    res = dxCallTerI32(e, nm[6] == 'u' ? DXOP_UBFE : DXOP_IBFE, wid, off, a);
    if (want_scc) return dxilCmp(e->m, DX_ICMP_NE, (in->nargs >= 3u) ? dxGetVal(e, av[2]) : res, dxilConstI32(e->m, 0u));
    return res;
  }
  if (!strcmp(nm, "s_bfm_b32")) {
    DxVal w = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, a, dxilConstI32(e->m, 31u), 0u);
    DxVal o = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, b, dxilConstI32(e->m, 31u), 0u);
    DxVal m = dxilBinop(e->m, DX_TY_I32, DX_BIN_SUB, dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, dxilConstI32(e->m, 1u), w, 0u), dxilConstI32(e->m, 1u), 0u);
    return dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, m, o, 0u);
  }
  if (!strcmp(nm, "s_brev_b32")) return dxCallUnaryBits(e, DXOP_BFREV, a);
  if (!strcmp(nm, "s_bcnt1_i32_b32")) {
    res = dxCallUnaryBits(e, DXOP_COUNTBITS, a);
    if (want_scc) return dxilCmp(e->m, DX_ICMP_NE, (in->nargs >= 2u) ? dxGetVal(e, av[1]) : res, dxilConstI32(e->m, 0u));
    return res;
  }
  if (!strcmp(nm, "s_ff1_i32_b32")) return dxCallUnaryBits(e, DXOP_FIRSTBIT_LO, a);
  if (!strcmp(nm, "s_flbit_i32_b32")) return dxCallUnaryBits(e, DXOP_FIRSTBIT_HI, a);
  if (!strcmp(nm, "s_flbit_i32")) return dxCallUnaryBits(e, DXOP_FIRSTBIT_SHI, a);
  if (!strcmp(nm, "s_sext_i32_i8")) {
    return dxilBinop(e->m, DX_TY_I32, DX_BIN_ASHR, dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, a, dxilConstI32(e->m, 24u), 0u), dxilConstI32(e->m, 24u), 0u);
  }
  if (!strcmp(nm, "s_sext_i32_i16")) {
    return dxilBinop(e->m, DX_TY_I32, DX_BIN_ASHR, dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, a, dxilConstI32(e->m, 16u), 0u), dxilConstI32(e->m, 16u), 0u);
  }
  if (!strcmp(nm, "s_abs_i32")) {
    DxVal neg = dxilBinop(e->m, DX_TY_I32, DX_BIN_SUB, dxilConstI32(e->m, 0u), a, 0u);
    res = dxilSelect(e->m, DX_TY_I32, dxilCmp(e->m, DX_ICMP_SLT, a, dxilConstI32(e->m, 0u)), neg, a);
    if (want_scc) return dxilCmp(e->m, DX_ICMP_NE, (in->nargs >= 2u) ? dxGetVal(e, av[1]) : res, dxilConstI32(e->m, 0u));
    return res;
  }
  if (!strcmp(nm, "s_pack_ll_b32_b16")) {
    return dxilBinop(e->m, DX_TY_I32, DX_BIN_OR,
                     dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, a, dxilConstI32(e->m, 0xffffu), 0u),
                     dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, b, dxilConstI32(e->m, 16u), 0u), 0u);
  }
  if (!strcmp(nm, "s_pack_lh_b32_b16")) {
    return dxilBinop(e->m, DX_TY_I32, DX_BIN_OR,
                     dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, a, dxilConstI32(e->m, 0xffffu), 0u),
                     dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, b, dxilConstI32(e->m, 0xffff0000u), 0u), 0u);
  }
  if (!strcmp(nm, "s_pack_hh_b32_b16")) {
    return dxilBinop(e->m, DX_TY_I32, DX_BIN_OR,
                     dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, a, dxilConstI32(e->m, 16u), 0u),
                     dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, b, dxilConstI32(e->m, 0xffff0000u), 0u), 0u);
  }
  if (!strcmp(nm, "s_lshl_b64") || !strcmp(nm, "s_lshr_b64") || !strcmp(nm, "s_ashr_i64")) {
    dxilAddSfi0(e->m, DX_SFI_INT64_OPS);
    DxVal sh = dxilCast(e->m, DX_TY_I64, DX_CAST_ZEXT, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, b, dxilConstI32(e->m, 63u), 0u));
    uint32_t bo = !strcmp(nm, "s_lshl_b64") ? DX_BIN_SHL : !strcmp(nm, "s_lshr_b64") ? DX_BIN_LSHR : DX_BIN_ASHR;
    res = dxilBinop(e->m, DX_TY_I64, bo, a, sh, 0u);
    if (want_scc) return dxilCmp(e->m, DX_ICMP_NE, (in->nargs >= 3u) ? dxGetVal(e, av[2]) : res, dxilConstI64(e->m, 0ull));
    return res;
  }
  if (!strcmp(nm, "s_bfm_b64")) {
    dxilAddSfi0(e->m, DX_SFI_INT64_OPS);
    DxVal w = dxilCast(e->m, DX_TY_I64, DX_CAST_ZEXT, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, a, dxilConstI32(e->m, 63u), 0u));
    DxVal o = dxilCast(e->m, DX_TY_I64, DX_CAST_ZEXT, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, b, dxilConstI32(e->m, 63u), 0u));
    DxVal m = dxilBinop(e->m, DX_TY_I64, DX_BIN_SUB, dxilBinop(e->m, DX_TY_I64, DX_BIN_SHL, dxilConstI64(e->m, 1ull), w, 0u), dxilConstI64(e->m, 1ull), 0u);
    return dxilBinop(e->m, DX_TY_I64, DX_BIN_SHL, m, o, 0u);
  }
  if (!strcmp(nm, "s_brev_b64")) {
    dxilAddSfi0(e->m, DX_SFI_INT64_OPS);
    DxVal lo = dxCallUnaryBits(e, DXOP_BFREV, dxilCast(e->m, DX_TY_I32, DX_CAST_TRUNC, a));
    DxVal hi = dxCallUnaryBits(e, DXOP_BFREV, dxilCast(e->m, DX_TY_I32, DX_CAST_TRUNC, dxilBinop(e->m, DX_TY_I64, DX_BIN_LSHR, a, dxilConstI64(e->m, 32ull), 0u)));
    return dxilBinop(e->m, DX_TY_I64, DX_BIN_OR, dxilCast(e->m, DX_TY_I64, DX_CAST_ZEXT, hi),
                     dxilBinop(e->m, DX_TY_I64, DX_BIN_SHL, dxilCast(e->m, DX_TY_I64, DX_CAST_ZEXT, lo), dxilConstI64(e->m, 32ull), 0u), 0u);
  }
  if (!strcmp(nm, "s_bcnt1_i32_b64")) {
    dxilAddSfi0(e->m, DX_SFI_INT64_OPS);
    DxVal lo = dxCallUnaryBits(e, DXOP_COUNTBITS, dxilCast(e->m, DX_TY_I32, DX_CAST_TRUNC, a));
    DxVal hi = dxCallUnaryBits(e, DXOP_COUNTBITS, dxilCast(e->m, DX_TY_I32, DX_CAST_TRUNC, dxilBinop(e->m, DX_TY_I64, DX_BIN_LSHR, a, dxilConstI64(e->m, 32ull), 0u)));
    res = dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, lo, hi, 0u);
    if (want_scc) return dxilCmp(e->m, DX_ICMP_NE, (in->nargs >= 2u) ? dxGetVal(e, av[1]) : res, dxilConstI32(e->m, 0u));
    return res;
  }
  if (!strcmp(nm, "s_bcnt0_i32_b32")) {
    res = dxilBinop(e->m, DX_TY_I32, DX_BIN_SUB, dxilConstI32(e->m, 32u), dxCallUnaryBits(e, DXOP_COUNTBITS, a), 0u);
    if (want_scc) return dxilCmp(e->m, DX_ICMP_NE, (in->nargs >= 2u) ? dxGetVal(e, av[1]) : res, dxilConstI32(e->m, 0u));
    return res;
  }
  if (!strcmp(nm, "s_ff1_i32_b64")) {
    dxilAddSfi0(e->m, DX_SFI_INT64_OPS);
    DxVal lo = dxilCast(e->m, DX_TY_I32, DX_CAST_TRUNC, a);
    DxVal hi = dxilCast(e->m, DX_TY_I32, DX_CAST_TRUNC, dxilBinop(e->m, DX_TY_I64, DX_BIN_LSHR, a, dxilConstI64(e->m, 32ull), 0u));
    DxVal c0 = dxilConstI32(e->m, 0u);
    DxVal f_lo = dxCallUnaryBits(e, DXOP_FIRSTBIT_LO, lo);
    DxVal f_hi = dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, dxilConstI32(e->m, 32u), dxCallUnaryBits(e, DXOP_FIRSTBIT_LO, hi), 0u);
    DxVal hi_sel = dxilSelect(e->m, DX_TY_I32, dxilCmp(e->m, DX_ICMP_NE, hi, c0), f_hi, dxilConstI32(e->m, ~0u));
    return dxilSelect(e->m, DX_TY_I32, dxilCmp(e->m, DX_ICMP_NE, lo, c0), f_lo, hi_sel);
  }
  if (!strcmp(nm, "s_flbit_i32_b64")) {
    dxilAddSfi0(e->m, DX_SFI_INT64_OPS);
    DxVal lo = dxilCast(e->m, DX_TY_I32, DX_CAST_TRUNC, a);
    DxVal hi = dxilCast(e->m, DX_TY_I32, DX_CAST_TRUNC, dxilBinop(e->m, DX_TY_I64, DX_BIN_LSHR, a, dxilConstI64(e->m, 32ull), 0u));
    DxVal c0 = dxilConstI32(e->m, 0u);
    DxVal f_hi = dxCallUnaryBits(e, DXOP_FIRSTBIT_HI, hi);
    DxVal f_lo = dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, dxilConstI32(e->m, 32u), dxCallUnaryBits(e, DXOP_FIRSTBIT_HI, lo), 0u);
    DxVal lo_sel = dxilSelect(e->m, DX_TY_I32, dxilCmp(e->m, DX_ICMP_NE, lo, c0), f_lo, dxilConstI32(e->m, ~0u));
    return dxilSelect(e->m, DX_TY_I32, dxilCmp(e->m, DX_ICMP_NE, hi, c0), f_hi, lo_sel);
  }
  if (!strcmp(nm, "s_bitset0_b32") || !strcmp(nm, "s_bitset1_b32")) {
    DxVal d = (in->nargs >= 2u) ? dxGetVal(e, av[1]) : dxilConstI32(e->m, 0u);
    DxVal m = dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, dxilConstI32(e->m, 1u), dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, a, dxilConstI32(e->m, 31u), 0u), 0u);
    if (nm[8] == '0') return dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, d, dxilBinop(e->m, DX_TY_I32, DX_BIN_XOR, m, dxilConstI32(e->m, ~0u), 0u), 0u);
    return dxilBinop(e->m, DX_TY_I32, DX_BIN_OR, d, m, 0u);
  }
  if (!strcmp(nm, "s_absdiff_i32")) {
    DxVal diff = dxilBinop(e->m, DX_TY_I32, DX_BIN_SUB, a, b, 0u);
    DxVal neg = dxilBinop(e->m, DX_TY_I32, DX_BIN_SUB, dxilConstI32(e->m, 0u), diff, 0u);
    res = dxilSelect(e->m, DX_TY_I32, dxilCmp(e->m, DX_ICMP_SLT, diff, dxilConstI32(e->m, 0u)), neg, diff);
    if (want_scc) return dxilCmp(e->m, DX_ICMP_NE, (in->nargs >= 3u) ? dxGetVal(e, av[2]) : res, dxilConstI32(e->m, 0u));
    return res;
  }
  if (!strcmp(nm, "s_bitreplicate_b64_b32")) {
    dxilAddSfi0(e->m, DX_SFI_INT64_OPS);
    DxVal x = dxilCast(e->m, DX_TY_I64, DX_CAST_ZEXT, a);
    x = dxilBinop(e->m, DX_TY_I64, DX_BIN_AND, dxilBinop(e->m, DX_TY_I64, DX_BIN_OR, x, dxilBinop(e->m, DX_TY_I64, DX_BIN_SHL, x, dxilConstI64(e->m, 16ull), 0u), 0u), dxilConstI64(e->m, 0x0000ffff0000ffffull), 0u);
    x = dxilBinop(e->m, DX_TY_I64, DX_BIN_AND, dxilBinop(e->m, DX_TY_I64, DX_BIN_OR, x, dxilBinop(e->m, DX_TY_I64, DX_BIN_SHL, x, dxilConstI64(e->m, 8ull), 0u), 0u), dxilConstI64(e->m, 0x00ff00ff00ff00ffull), 0u);
    x = dxilBinop(e->m, DX_TY_I64, DX_BIN_AND, dxilBinop(e->m, DX_TY_I64, DX_BIN_OR, x, dxilBinop(e->m, DX_TY_I64, DX_BIN_SHL, x, dxilConstI64(e->m, 4ull), 0u), 0u), dxilConstI64(e->m, 0x0f0f0f0f0f0f0f0full), 0u);
    x = dxilBinop(e->m, DX_TY_I64, DX_BIN_AND, dxilBinop(e->m, DX_TY_I64, DX_BIN_OR, x, dxilBinop(e->m, DX_TY_I64, DX_BIN_SHL, x, dxilConstI64(e->m, 2ull), 0u), 0u), dxilConstI64(e->m, 0x3333333333333333ull), 0u);
    x = dxilBinop(e->m, DX_TY_I64, DX_BIN_AND, dxilBinop(e->m, DX_TY_I64, DX_BIN_OR, x, dxilBinop(e->m, DX_TY_I64, DX_BIN_SHL, x, dxilConstI64(e->m, 1ull), 0u), 0u), dxilConstI64(e->m, 0x5555555555555555ull), 0u);
    return dxilBinop(e->m, DX_TY_I64, DX_BIN_MUL, x, dxilConstI64(e->m, 3ull), 0u);
  }
  if (!strcmp(nm, "s_mul_hi_u32") || !strcmp(nm, "s_mul_hi_i32")) {
    dxilAddSfi0(e->m, DX_SFI_INT64_OPS);
    uint32_t ext = (nm[9] == 'u') ? DX_CAST_ZEXT : DX_CAST_SEXT;
    DxVal p = dxilBinop(e->m, DX_TY_I64, DX_BIN_MUL, dxilCast(e->m, DX_TY_I64, ext, a), dxilCast(e->m, DX_TY_I64, ext, b), 0u);
    return dxilCast(e->m, DX_TY_I32, DX_CAST_TRUNC, dxilBinop(e->m, DX_TY_I64, DX_BIN_LSHR, p, dxilConstI64(e->m, 32ull), 0u));
  }

  dxFail(e, "unsupported SALU %s", nm);
  return dxilConstI32(e->m, 0u);
}

static DxVal dxEmitPerm1(DxEmit *e, DxVal a, DxVal b, DxVal x64, DxVal s) {
  DxVal c0 = dxilConstI32(e->m, 0u), c255 = dxilConstI32(e->m, 255u);
  DxVal sh = dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, s, dxilConstI32(e->m, 7u), 0u), dxilConstI32(e->m, 3u), 0u);
  DxVal by = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxilCast(e->m, DX_TY_I32, DX_CAST_TRUNC, dxilBinop(e->m, DX_TY_I64, DX_BIN_LSHR, x64, dxilCast(e->m, DX_TY_I64, DX_CAST_ZEXT, sh), 0u)), c255, 0u);
  DxVal src = dxilSelect(e->m, DX_TY_I32, dxilCmp(e->m, DX_ICMP_NE, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, s, dxilConstI32(e->m, 2u), 0u), c0), a, b);
  DxVal sbit = dxilSelect(e->m, DX_TY_I32, dxilCmp(e->m, DX_ICMP_NE, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, s, dxilConstI32(e->m, 1u), 0u), c0), dxilConstI32(e->m, 31u), dxilConstI32(e->m, 15u));
  DxVal sgn = dxilSelect(e->m, DX_TY_I32, dxilCmp(e->m, DX_ICMP_NE, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, src, sbit, 0u), dxilConstI32(e->m, 1u), 0u), c0), c255, c0);
  DxVal r8  = dxilSelect(e->m, DX_TY_I32, dxilCmp(e->m, DX_ICMP_UGE, s, dxilConstI32(e->m, 8u)), sgn, by);
  DxVal r12 = dxilSelect(e->m, DX_TY_I32, dxilCmp(e->m, DX_ICMP_EQ, s, dxilConstI32(e->m, 12u)), c0, r8);
  return dxilSelect(e->m, DX_TY_I32, dxilCmp(e->m, DX_ICMP_UGT, s, dxilConstI32(e->m, 12u)), c255, r12);
}

static DxVal dxF16ToF32(DxEmit *e, DxVal h16) {
  if (e->native_f16) {
    return dxilCast(e->m, DX_TY_FLOAT, DX_CAST_FPEXT, dxI32ToHalf(e, h16));
  }
  DxVal fa[2] = { dxilConstI32(e->m, DXOP_F16_TO_F32), dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, h16, dxilConstI32(e->m, 0xffffu), 0u) };
  return dxilCall(e->m, DX_FN_F16_TO_F32, fa, 2u);
}

static DxVal dxF32ToF16(DxEmit *e, DxVal f32) {
  if (e->native_f16) {
    dxilAddSfi0(e->m, DX_SFI_NATIVE_16BIT);
    DxVal h = dxilCast(e->m, DX_TY_HALF, DX_CAST_FPTRUNC, f32);
    return dxHalfToI32(e, h);
  }
  DxVal fa[2] = { dxilConstI32(e->m, DXOP_F32_TO_F16), f32 };
  return dxilCall(e->m, DX_FN_F32_TO_F16, fa, 2u);
}

static int dxIsNativeScalarF16(const char *nm, int fmf_on) {
  if (!strcmp(nm, "v_add_f16") || !strcmp(nm, "v_sub_f16") || !strcmp(nm, "v_subrev_f16") ||
      !strcmp(nm, "v_mul_f16") || !strcmp(nm, "v_fma_f16") || !strcmp(nm, "v_fmac_f16") ||
      !strcmp(nm, "v_min_f16") || !strcmp(nm, "v_max_f16") ||
      !strcmp(nm, "v_min3_f16") || !strcmp(nm, "v_max3_f16") || !strcmp(nm, "v_med3_f16") ||
      !strcmp(nm, "v_trunc_f16") || !strcmp(nm, "v_floor_f16") || !strcmp(nm, "v_ceil_f16") ||
      !strcmp(nm, "v_rndne_f16"))
    return 1;
  if (fmf_on &&
      (!strcmp(nm, "v_rcp_f16") || !strcmp(nm, "v_sqrt_f16") || !strcmp(nm, "v_rsq_f16") ||
       !strcmp(nm, "v_log_f16") || !strcmp(nm, "v_exp_f16") || !strcmp(nm, "v_fract_f16")))
    return 1;
  return 0;
}

// The 64-bit float steps of dxil_f64.h as DXIL.
static inline DxVal dxQ(DxEmit *e, unsigned op, DxVal a, DxVal b) { return dxilBinop(e->m, DX_TY_I64, op, a, b, 0u); }
static inline DxVal dxI(DxEmit *e, unsigned op, DxVal a, DxVal b) { return dxilBinop(e->m, DX_TY_I32, op, a, b, 0u); }
static inline DxVal dxB(DxEmit *e, unsigned op, DxVal a, DxVal b) { return dxilBinop(e->m, DX_TY_I1, op, a, b, 0u); }
#define F64_Q DxVal
#define F64_I DxVal
#define F64_B DxVal
#define F64_FN(n) dx##n
#define F64_CTX DxEmit *e_,
#define QK(k) dxilConstI64(e_->m, k)
#define IK(k) dxilConstI32(e_->m, k)
#define QAND(a, b) dxQ(e_, DX_BIN_AND, a, b)
#define QOR(a, b) dxQ(e_, DX_BIN_OR, a, b)
#define QXOR(a, b) dxQ(e_, DX_BIN_XOR, a, b)
#define QADD(a, b) dxQ(e_, DX_BIN_ADD, a, b)
#define QSUB(a, b) dxQ(e_, DX_BIN_SUB, a, b)
#define QSHL(a, b) dxQ(e_, DX_BIN_SHL, a, b)
#define QSHR(a, b) dxQ(e_, DX_BIN_LSHR, a, b)
#define QLT(a, b) dxilCmp(e_->m, DX_ICMP_ULT, a, b)
#define QGT(a, b) dxilCmp(e_->m, DX_ICMP_UGT, a, b)
#define QGE(a, b) dxilCmp(e_->m, DX_ICMP_UGE, a, b)
#define QEQ(a, b) dxilCmp(e_->m, DX_ICMP_EQ, a, b)
#define QNE(a, b) dxilCmp(e_->m, DX_ICMP_NE, a, b)
#define ILT QLT
#define IGT QGT
#define IEQ QEQ
#define INE QNE
#define QSEL(c, a, b) dxilSelect(e_->m, DX_TY_I64, c, a, b)
#define ISEL(c, a, b) dxilSelect(e_->m, DX_TY_I32, c, a, b)
#define BAND(a, b) dxB(e_, DX_BIN_AND, a, b)
#define BOR(a, b) dxB(e_, DX_BIN_OR, a, b)
#define QLO(a) dxilCast(e_->m, DX_TY_I32, DX_CAST_TRUNC, a)
#define QHI(a) QLO(QSHR(a, QK(32)))
#define QOFI(a) dxilCast(e_->m, DX_TY_I64, DX_CAST_ZEXT, a)
#define IAND(a, b) dxI(e_, DX_BIN_AND, a, b)
#define IOR(a, b) dxI(e_, DX_BIN_OR, a, b)
#define IADD(a, b) dxI(e_, DX_BIN_ADD, a, b)
#define ISUB(a, b) dxI(e_, DX_BIN_SUB, a, b)
#define ISHL(a, b) dxI(e_, DX_BIN_SHL, a, b)
#define ISHR(a, b) dxI(e_, DX_BIN_LSHR, a, b)
#define ICLZ(a) dxCallUnaryBits(e_, DXOP_FIRSTBIT_HI, a)
#include "dxil_f64.h"
#undef F64_FN
#undef F64_CTX
#undef F64_Q
#undef F64_I
#undef F64_B

static DxVal dxEmitValu(DxEmit *e, const V2Inst *in) {
  const V2Val *av = e->fn->args + in->arg_off;
  if (in->kind == V2_OP_MUL_LEGACY) {
    unsigned ml = (unsigned)((in->imm64 >> 16) & 3u);
    DxVal fa = dxModOp(e, av[0], 'f', v2ModNeg(in->aux1,0), v2ModAbs(in->aux1,0), 0, v2ModSel(in->aux1,0));
    DxVal fb = dxModOp(e, av[1], 'f', v2ModNeg(in->aux1,1), v2ModAbs(in->aux1,1), 0, v2ModSel(in->aux1,1));
    return dxFromF32(e, dxApplyFloatOutMods(e, dxMulLegacyF32Ex(e, fa, fb, ml), in->flags));
  }
  if (in->kind == V2_OP_MAD_LEGACY) {
    unsigned ml = (unsigned)((in->imm64 >> 16) & 3u);
    DxVal fa = dxModOp(e, av[0], 'f', v2ModNeg(in->aux1,0), v2ModAbs(in->aux1,0), 0, v2ModSel(in->aux1,0));
    DxVal fb = dxModOp(e, av[1], 'f', v2ModNeg(in->aux1,1), v2ModAbs(in->aux1,1), 0, v2ModSel(in->aux1,1));
    DxVal fc = dxModOp(e, av[2], 'f', v2ModNeg(in->aux1,2), v2ModAbs(in->aux1,2), 0, v2ModSel(in->aux1,2));
    DxVal pr = dxMulLegacyF32Ex(e, fa, fb, ml);
    DxVal sm = dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_ADD, pr, fc, e->fp_fmf);
    return dxFromF32(e, dxApplyFloatOutMods(e, sm, in->flags));
  }
  if (in->aux0 >= (uint32_t)V2_NVECTOR_ROWS) {
    if (in->aux0 >= V2_VSUB_FMA_MIX_F32 && in->aux0 <= V2_VSUB_FMA_MIXHI_F16) {
      unsigned sel = in->aux1 & 7u, selHi = (in->aux1 >> 3) & 7u, neg = (in->aux1 >> 6) & 7u, negHi = (in->aux1 >> 9) & 7u;
      DxVal x[3];
      for (int k = 0; k < 3; k++) {
        DxVal u = dxGetVal(e, av[k]);
        if (!((selHi >> k) & 1u)) {
          if ((negHi >> k) & 1u) u = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, u, dxilConstI32(e->m, 0x7fffffffu), 0u);
          if ((neg >> k) & 1u)   u = dxilBinop(e->m, DX_TY_I32, DX_BIN_XOR, u, dxilConstI32(e->m, 0x80000000u), 0u);
          x[k] = dxAsF32(e, u);
        } else if (e->native_f16) {
          if ((sel >> k) & 1u) u = dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, u, dxilConstI32(e->m, 16u), 0u);
          DxVal h = dxApplyHalfInMods(e, dxI32ToHalf(e, u), (int)((negHi >> k) & 1u), (int)((neg >> k) & 1u));
          x[k] = dxilCast(e->m, DX_TY_FLOAT, DX_CAST_FPEXT, h);
        } else {
          if ((sel >> k) & 1u) u = dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, u, dxilConstI32(e->m, 16u), 0u);
          u = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, u, dxilConstI32(e->m, 0xffffu), 0u);
          if ((negHi >> k) & 1u) u = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, u, dxilConstI32(e->m, 0x7fffu), 0u);
          if ((neg >> k) & 1u)   u = dxilBinop(e->m, DX_TY_I32, DX_BIN_XOR, u, dxilConstI32(e->m, 0x8000u), 0u);
          x[k] = dxF16ToF32(e, u);
        }
      }
      DxVal f = dxApplyFloatOutMods(e, dxCallTerF32(e, DXOP_FMA, x[0], x[1], x[2]), in->flags);
      if (in->aux0 == V2_VSUB_FMA_MIX_F32) return dxFromF32(e, f);
      DxVal h16 = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxF32ToF16(e, f), dxilConstI32(e->m, 0xffffu), 0u);
      DxVal old = dxGetVal(e, av[3]);
      if (in->aux0 == V2_VSUB_FMA_MIXLO_F16)
        return dxilBinop(e->m, DX_TY_I32, DX_BIN_OR, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, old, dxilConstI32(e->m, 0xffff0000u), 0u), h16, 0u);
      return dxilBinop(e->m, DX_TY_I32, DX_BIN_OR, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, old, dxilConstI32(e->m, 0xffffu), 0u),
                       dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, h16, dxilConstI32(e->m, 16u), 0u), 0u);
    }
    if (in->aux0 == V2_VSUB_MAD_U64_U32) {
      dxilAddSfi0(e->m, DX_SFI_INT64_OPS);
      DxVal p = dxilBinop(e->m, DX_TY_I64, DX_BIN_MUL, dxilCast(e->m, DX_TY_I64, DX_CAST_ZEXT, dxGetVal(e, av[0])),
                          dxilCast(e->m, DX_TY_I64, DX_CAST_ZEXT, dxGetVal(e, av[1])), 0u);
      return dxilBinop(e->m, DX_TY_I64, DX_BIN_ADD, p, dxGetVal(e, av[2]), 0u);
    }
    if (in->aux0 == V2_VSUB_CVT_F32_U16 || in->aux0 == V2_VSUB_CVT_F32_I16) {
      DxVal u = dxGetVal(e, av[0]);
      if (in->aux1 & 1u) u = dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, u, dxilConstI32(e->m, 16u), 0u);
      if (in->aux0 == V2_VSUB_CVT_F32_U16) {
        u = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, u, dxilConstI32(e->m, 0xffffu), 0u);
        return dxFromF32(e, dxApplyFloatOutMods(e, dxilCast(e->m, DX_TY_FLOAT, DX_CAST_UITOFP, u), in->flags));
      } else {
        u = dxilBinop(e->m, DX_TY_I32, DX_BIN_ASHR, dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, u, dxilConstI32(e->m, 16u), 0u), dxilConstI32(e->m, 16u), 0u);
        return dxFromF32(e, dxApplyFloatOutMods(e, dxilCast(e->m, DX_TY_FLOAT, DX_CAST_SITOFP, u), in->flags));
      }
    }
    if (in->aux0 >= V2_VSUB_PK_BASE && in->aux0 < V2_VSUB_PK_BASE + (uint32_t)V2_NPK_ROWS) {
      unsigned pk = in->aux0 - V2_VSUB_PK_BASE;
      const V2PkRow *pr = &v2PkRows[pk];
      unsigned sel = in->aux1 & 7u, selHi = (in->aux1 >> 3) & 7u, neg = (in->aux1 >> 6) & 7u, negHi = (in->aux1 >> 9) & 7u;
      int clamp = (in->flags & V2_F_CLAMP) != 0u;
      if (pk <= 4u && e->native_f16) { // R86-69B: native DX_TY_HALF packed half2 (add, mul, fma, min, max)
        DxVal hlo[3], hhi[3];
        for (int k = 0; k < pr->n; k++) {
          DxVal u = dxGetVal(e, av[k]);
          int s0 = ((sel >> k) & 1u) != 0u, s1 = ((selHi >> k) & 1u) != 0u;
          DxVal u_lo = (!s0 || !s1) ? dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, u, dxilConstI32(e->m, 0xffffu), 0u) : DX_VAL_NONE;
          DxVal u_hi = (s0 || s1) ? dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, u, dxilConstI32(e->m, 16u), 0u) : DX_VAL_NONE;
          hlo[k] = dxApplyHalfInMods(e, dxI32ToHalf(e, s0 ? u_hi : u_lo), 0, (int)((neg >> k) & 1u));
          hhi[k] = dxApplyHalfInMods(e, dxI32ToHalf(e, s1 ? u_hi : u_lo), 0, (int)((negHi >> k) & 1u));
        }
        DxVal out[2];
        for (int lane = 0; lane < 2; lane++) {
          DxVal a0 = lane ? hhi[0] : hlo[0], a1 = lane ? hhi[1] : hlo[1], a2 = (pr->n >= 3) ? (lane ? hhi[2] : hlo[2]) : DX_VAL_NONE;
          DxVal r = DX_VAL_NONE;
          if (pk == 0u) r = dxilBinop(e->m, DX_TY_HALF, DX_BIN_ADD, a0, a1, e->fp_fmf);
          else if (pk == 1u) r = dxilBinop(e->m, DX_TY_HALF, DX_BIN_MUL, a0, a1, e->fp_fmf);
          else if (pk == 2u) r = dxCallTerF16(e, DXOP_FMAD, a0, a1, a2);
          else if (pk == 3u) r = dxCallBinF16(e, DXOP_FMIN, a0, a1);
          else r = dxCallBinF16(e, DXOP_FMAX, a0, a1);
          r = dxApplyHalfOutMods(e, r, in->flags);
          out[lane] = dxHalfToI32(e, r);
        }
        return dxilBinop(e->m, DX_TY_I32, DX_BIN_OR, out[0], dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, out[1], dxilConstI32(e->m, 16u), 0u), 0u);
      }
      DxVal lo[3], hi[3];
      for (int k = 0; k < pr->n; k++) {
        DxVal u = dxGetVal(e, av[k]);
        DxVal u_lo = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, u, dxilConstI32(e->m, 0xffffu), 0u);
        DxVal u_hi = dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, u, dxilConstI32(e->m, 16u), 0u);
        lo[k] = ((sel >> k) & 1u) ? u_hi : u_lo;
        hi[k] = ((selHi >> k) & 1u) ? u_hi : u_lo;
        if ((neg >> k) & 1u)   lo[k] = dxilBinop(e->m, DX_TY_I32, DX_BIN_XOR, lo[k], dxilConstI32(e->m, 0x8000u), 0u);
        if ((negHi >> k) & 1u) hi[k] = dxilBinop(e->m, DX_TY_I32, DX_BIN_XOR, hi[k], dxilConstI32(e->m, 0x8000u), 0u);
      }
      DxVal out[2];
      for (int lane = 0; lane < 2; lane++) {
        DxVal a0 = lane ? hi[0] : lo[0], a1 = lane ? hi[1] : lo[1], a2 = (pr->n >= 3) ? (lane ? hi[2] : lo[2]) : DX_VAL_NONE;
        if (pk <= 4u) { // half2: add, mul, fma, min, max
          DxVal f0 = dxF16ToF32(e, a0), f1 = dxF16ToF32(e, a1);
          DxVal r = DX_VAL_NONE;
          if (pk == 0u) r = dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_ADD, f0, f1, e->fp_fmf);
          else if (pk == 1u) r = dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_MUL, f0, f1, e->fp_fmf);
          else if (pk == 2u) r = dxCallTerF32(e, DXOP_FMA, f0, f1, dxF16ToF32(e, a2));
          else if (pk == 3u) r = dxCallBinF32(e, DXOP_FMIN, f0, f1);
          else r = dxCallBinF32(e, DXOP_FMAX, f0, f1);
          if (clamp) r = dxCallUnaryF32(e, DXOP_SATURATE, r);
          out[lane] = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxF32ToF16(e, r), dxilConstI32(e->m, 0xffffu), 0u);
        } else {
          DxVal r = DX_VAL_NONE;
          if (pk == 5u || pk == 7u) r = dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, a0, a1, 0u);
          else if (pk == 6u || pk == 8u) r = dxilBinop(e->m, DX_TY_I32, DX_BIN_SUB, a0, a1, 0u);
          else if (pk == 9u) r = dxilBinop(e->m, DX_TY_I32, DX_BIN_MUL, a0, a1, 0u);
          else if (pk == 10u) r = dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, a1, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, a0, dxilConstI32(e->m, 15u), 0u), 0u);
          else if (pk == 11u) r = dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, a1, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, a0, dxilConstI32(e->m, 15u), 0u), 0u);
          else if (pk == 12u) r = dxCallBinI32(e, DXOP_UMIN, a0, a1);
          else if (pk == 13u) r = dxCallBinI32(e, DXOP_UMAX, a0, a1);
          else {
            DxVal s0 = dxilBinop(e->m, DX_TY_I32, DX_BIN_ASHR, dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, a0, dxilConstI32(e->m, 16u), 0u), dxilConstI32(e->m, 16u), 0u);
            DxVal s1 = dxilBinop(e->m, DX_TY_I32, DX_BIN_ASHR, dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, a1, dxilConstI32(e->m, 16u), 0u), dxilConstI32(e->m, 16u), 0u);
            r = dxCallBinI32(e, (pk == 14u) ? DXOP_IMIN : DXOP_IMAX, s0, s1);
          }
          out[lane] = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, r, dxilConstI32(e->m, 0xffffu), 0u);
        }
      }
      return dxilBinop(e->m, DX_TY_I32, DX_BIN_OR, out[0], dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, out[1], dxilConstI32(e->m, 16u), 0u), 0u);
    }
    dxFail(e, "unsupported VALU subop 0x%x", in->aux0);
    return dxilConstI32(e->m, 0u);
  }

  const V2VectorRow *vr = &v2VectorRows[in->aux0];
  const char *nm = vr->name;
  unsigned n = (unsigned)strlen(vr->type) - 1u;
  uint32_t mods = in->aux1;
  unsigned dstSel = (unsigned)(in->imm64 & 0xfu);
  unsigned dstUnused = (unsigned)((in->imm64 >> 4) & 0xfu);
  unsigned opsel = (unsigned)((in->imm64 >> 8) & 0xfu);
  int is_sdwa = ((in->imm64 >> 12) & 1u) != 0u;
  int has_old = ((in->imm64 >> 13) & 1u) != 0u;

  char rt = vr->type[0];
  int is16r = (rt == 'h' || rt == 'w' || rt == 's');
  int use_h16 = (rt == 'h' && e->native_f16 && ((in->flags & V2_F_OMOD_MASK) == 0u) &&
                 dxIsNativeScalarF16(nm, e->fp_fmf != 0u));
  int cvt_f32_h16 = (e->native_f16 && !strcmp(nm, "v_cvt_f32_f16"));

  DxVal op[4] = { DX_VAL_NONE, DX_VAL_NONE, DX_VAL_NONE, DX_VAL_NONE };
  for (unsigned k = 0; k < n && k < 4u; k++) {
    char tc = vr->type[1u + k];
    if (tc == 'm' || tc == 'U' || tc == 'L') op[k] = dxGetVal(e, av[k]);
    else if (tc == 'h' && (use_h16 || cvt_f32_h16))
      op[k] = dxModHalfOp(e, av[k], v2ModNeg(mods, (int)k), v2ModAbs(mods, (int)k), v2ModSext(mods, (int)k), v2ModSel(mods, (int)k));
    else op[k] = dxModOp(e, av[k], tc, v2ModNeg(mods, (int)k), v2ModAbs(mods, (int)k), v2ModSext(mods, (int)k), v2ModSel(mods, (int)k));
  }
  // v_mac / v_fmac take accumulator as extra last arg
  if ((!strcmp(nm, "v_fmac_f32") || !strcmp(nm, "v_mac_f32") || !strcmp(nm, "v_mac_legacy_f32")) && in->nargs > n) {
    op[2] = dxAsF32(e, dxGetVal(e, av[n]));
  } else if (!strcmp(nm, "v_fmac_f16") && in->nargs > n) {
    op[2] = use_h16 ? dxModHalfOp(e, av[n], 0, 0, 0, (opsel & 8u) ? 5 : 6)
                    : dxModOp(e, av[n], 'h', 0, 0, 0, (opsel & 8u) ? 5 : 6);
  }

  // Compute raw result (i32 or i64)
  DxVal out_val = DX_VAL_NONE;
  // --- 64-bit integer shifts ---
  if (!strcmp(nm, "v_lshlrev_b64") || !strcmp(nm, "v_lshrrev_b64") || !strcmp(nm, "v_ashrrev_i64")) {
    dxilAddSfi0(e->m, DX_SFI_INT64_OPS);
    DxVal sh = dxilCast(e->m, DX_TY_I64, DX_CAST_ZEXT, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, op[0], dxilConstI32(e->m, 63u), 0u));
    uint32_t bo = !strcmp(nm, "v_lshlrev_b64") ? DX_BIN_SHL : !strcmp(nm, "v_lshrrev_b64") ? DX_BIN_LSHR : DX_BIN_ASHR;
    return dxilBinop(e->m, DX_TY_I64, bo, op[1], sh, 0u);
  }
  // --- 64-bit float: the same whole-number arithmetic as the text route ---
  if ((dxLean() & LEAN_F64) && (!strcmp(nm, "v_add_f64") || !strcmp(nm, "v_cvt_f32_f64"))) {
    if (((in->imm64 >> 15) & 1u) || is_sdwa || (rt == 'D' && (in->flags & (V2_F_CLAMP | V2_F_OMOD_MASK)))) {
      dxFail(e, "%s with a rounding mode, clamp or multiplier", nm);
      return rt == 'D' ? dxilConstI64(e->m, 0ull) : dxilConstI32(e->m, 0u);
    }
    dxilAddSfi0(e->m, DX_SFI_INT64_OPS);
    for (unsigned k = 0; k < n; k++) {
      if (v2ModAbs(mods, (int)k)) op[k] = dxQ(e, DX_BIN_AND, op[k], dxilConstI64(e->m, 0x7fffffffffffffffull));
      if (v2ModNeg(mods, (int)k)) op[k] = dxQ(e, DX_BIN_XOR, op[k], dxilConstI64(e->m, 0x8000000000000000ull));
    }
    if (rt == 'D') return dxAddF64(e, op[0], op[1]);
    DxVal r = dxF64ToF32(e, op[0], (int)((in->imm64 >> 14) & 1u));
    return (in->flags & (V2_F_CLAMP | V2_F_OMOD_MASK)) ? dxFromF32(e, dxApplyFloatOutMods(e, dxAsF32(e, r), in->flags)) : r;
  }
  // --- 16-bit integer ---
  if (!strcmp(nm, "v_lshlrev_b16")) out_val = dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, op[1], dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, op[0], dxilConstI32(e->m, 15u), 0u), 0u);
  else if (!strcmp(nm, "v_lshrrev_b16")) out_val = dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, op[1], dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, op[0], dxilConstI32(e->m, 15u), 0u), 0u);
  else if (!strcmp(nm, "v_ashrrev_i16")) out_val = dxilBinop(e->m, DX_TY_I32, DX_BIN_ASHR, op[1], dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, op[0], dxilConstI32(e->m, 15u), 0u), 0u);
  else if (!strcmp(nm, "v_add_nc_u16"))  out_val = dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, op[0], op[1], 0u);
  else if (!strcmp(nm, "v_sub_nc_u16"))  out_val = dxilBinop(e->m, DX_TY_I32, DX_BIN_SUB, op[0], op[1], 0u);
  else if (!strcmp(nm, "v_mul_lo_u16"))  out_val = dxilBinop(e->m, DX_TY_I32, DX_BIN_MUL, op[0], op[1], 0u);
  // --- Bitwise / 32-bit Integer ---
  else if (!strcmp(nm, "v_mov_b32")) out_val = op[0];
  else if (!strcmp(nm, "v_not_b32")) out_val = dxilBinop(e->m, DX_TY_I32, DX_BIN_XOR, op[0], dxilConstI32(e->m, ~0u), 0u);
  else if (!strcmp(nm, "v_bfrev_b32")) out_val = dxCallUnaryBits(e, DXOP_BFREV, op[0]);
  else if (!strcmp(nm, "v_ffbl_b32")) out_val = dxCallUnaryBits(e, DXOP_FIRSTBIT_LO, op[0]);
  else if (!strcmp(nm, "v_ffbh_u32")) out_val = dxCallUnaryBits(e, DXOP_FIRSTBIT_HI, op[0]);
  else if (!strcmp(nm, "v_ffbh_i32")) out_val = dxCallUnaryBits(e, DXOP_FIRSTBIT_SHI, op[0]);
  else if (!strcmp(nm, "v_and_b32")) out_val = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, op[0], op[1], 0u);
  else if (!strcmp(nm, "v_or_b32"))  out_val = dxilBinop(e->m, DX_TY_I32, DX_BIN_OR, op[0], op[1], 0u);
  else if (!strcmp(nm, "v_xor_b32")) out_val = dxilBinop(e->m, DX_TY_I32, DX_BIN_XOR, op[0], op[1], 0u);
  else if (!strcmp(nm, "v_xnor_b32")) out_val = dxilBinop(e->m, DX_TY_I32, DX_BIN_XOR, dxilBinop(e->m, DX_TY_I32, DX_BIN_XOR, op[0], op[1], 0u), dxilConstI32(e->m, ~0u), 0u);
  else if (!strcmp(nm, "v_lshlrev_b32")) out_val = dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, op[1], dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, op[0], dxilConstI32(e->m, 31u), 0u), 0u);
  else if (!strcmp(nm, "v_lshrrev_b32")) out_val = dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, op[1], dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, op[0], dxilConstI32(e->m, 31u), 0u), 0u);
  else if (!strcmp(nm, "v_ashrrev_i32")) out_val = dxilBinop(e->m, DX_TY_I32, DX_BIN_ASHR, op[1], dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, op[0], dxilConstI32(e->m, 31u), 0u), 0u);
  else if (!strcmp(nm, "v_add_nc_u32")) out_val = dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, op[0], op[1], 0u);
  else if (!strcmp(nm, "v_sub_nc_u32")) out_val = dxilBinop(e->m, DX_TY_I32, DX_BIN_SUB, op[0], op[1], 0u);
  else if (!strcmp(nm, "v_subrev_nc_u32")) out_val = dxilBinop(e->m, DX_TY_I32, DX_BIN_SUB, op[1], op[0], 0u);
  else if (!strcmp(nm, "v_min_i32")) out_val = dxCallBinI32(e, DXOP_IMIN, op[0], op[1]);
  else if (!strcmp(nm, "v_max_i32")) out_val = dxCallBinI32(e, DXOP_IMAX, op[0], op[1]);
  else if (!strcmp(nm, "v_min_u32")) out_val = dxCallBinI32(e, DXOP_UMIN, op[0], op[1]);
  else if (!strcmp(nm, "v_max_u32")) out_val = dxCallBinI32(e, DXOP_UMAX, op[0], op[1]);
  else if (!strcmp(nm, "v_min3_i32")) out_val = dxCallBinI32(e, DXOP_IMIN, dxCallBinI32(e, DXOP_IMIN, op[0], op[1]), op[2]);
  else if (!strcmp(nm, "v_max3_i32")) out_val = dxCallBinI32(e, DXOP_IMAX, dxCallBinI32(e, DXOP_IMAX, op[0], op[1]), op[2]);
  else if (!strcmp(nm, "v_min3_u32")) out_val = dxCallBinI32(e, DXOP_UMIN, dxCallBinI32(e, DXOP_UMIN, op[0], op[1]), op[2]);
  else if (!strcmp(nm, "v_max3_u32")) out_val = dxCallBinI32(e, DXOP_UMAX, dxCallBinI32(e, DXOP_UMAX, op[0], op[1]), op[2]);
  else if (!strcmp(nm, "v_med3_i32") || !strcmp(nm, "v_med3_u32")) {
    uint32_t mn = (nm[7] == 'i') ? DXOP_IMIN : DXOP_UMIN, mx = (nm[7] == 'i') ? DXOP_IMAX : DXOP_UMAX;
    out_val = dxCallBinI32(e, mx, dxCallBinI32(e, mn, op[0], op[1]), dxCallBinI32(e, mn, dxCallBinI32(e, mx, op[0], op[1]), op[2]));
  } else if (!strcmp(nm, "v_mul_lo_u32")) out_val = dxilBinop(e->m, DX_TY_I32, DX_BIN_MUL, op[0], op[1], 0u);
  else if (!strcmp(nm, "v_mul_hi_u32") || !strcmp(nm, "v_mul_hi_i32")) {
    dxilAddSfi0(e->m, DX_SFI_INT64_OPS);
    uint32_t ext = (nm[9] == 'u') ? DX_CAST_ZEXT : DX_CAST_SEXT;
    DxVal p = dxilBinop(e->m, DX_TY_I64, DX_BIN_MUL, dxilCast(e->m, DX_TY_I64, ext, op[0]), dxilCast(e->m, DX_TY_I64, ext, op[1]), 0u);
    out_val = dxilCast(e->m, DX_TY_I32, DX_CAST_TRUNC, dxilBinop(e->m, DX_TY_I64, DX_BIN_LSHR, p, dxilConstI64(e->m, 32ull), 0u));
  } else if (!strcmp(nm, "v_mul_hi_u32_u24") || !strcmp(nm, "v_mul_hi_i32_i24")) {
    dxilAddSfi0(e->m, DX_SFI_INT64_OPS);
    int isu = (nm[9] == 'u');
    DxVal a24, b24;
    if (isu) {
      DxVal m24 = dxilConstI32(e->m, 0xffffffu);
      a24 = dxilCast(e->m, DX_TY_I64, DX_CAST_ZEXT, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, op[0], m24, 0u));
      b24 = dxilCast(e->m, DX_TY_I64, DX_CAST_ZEXT, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, op[1], m24, 0u));
    } else {
      DxVal c8 = dxilConstI32(e->m, 8u);
      a24 = dxilCast(e->m, DX_TY_I64, DX_CAST_SEXT, dxilBinop(e->m, DX_TY_I32, DX_BIN_ASHR, dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, op[0], c8, 0u), c8, 0u));
      b24 = dxilCast(e->m, DX_TY_I64, DX_CAST_SEXT, dxilBinop(e->m, DX_TY_I32, DX_BIN_ASHR, dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, op[1], c8, 0u), c8, 0u));
    }
    DxVal p = dxilBinop(e->m, DX_TY_I64, DX_BIN_MUL, a24, b24, 0u);
    out_val = dxilCast(e->m, DX_TY_I32, DX_CAST_TRUNC, dxilBinop(e->m, DX_TY_I64, DX_BIN_LSHR, p, dxilConstI64(e->m, 32ull), 0u));
  } else if (!strcmp(nm, "v_mul_u32_u24") || !strcmp(nm, "v_mad_u32_u24")) {
    DxVal m24 = dxilConstI32(e->m, 0xffffffu);
    DxVal pr = dxilBinop(e->m, DX_TY_I32, DX_BIN_MUL, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, op[0], m24, 0u), dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, op[1], m24, 0u), 0u);
    out_val = (nm[3] == 'a') ? dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, pr, op[2], 0u) : pr;
  } else if (!strcmp(nm, "v_mul_i32_i24") || !strcmp(nm, "v_mad_i32_i24")) {
    DxVal c8 = dxilConstI32(e->m, 8u);
    DxVal a24 = dxilBinop(e->m, DX_TY_I32, DX_BIN_ASHR, dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, op[0], c8, 0u), c8, 0u);
    DxVal b24 = dxilBinop(e->m, DX_TY_I32, DX_BIN_ASHR, dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, op[1], c8, 0u), c8, 0u);
    DxVal pr = dxilBinop(e->m, DX_TY_I32, DX_BIN_MUL, a24, b24, 0u);
    out_val = (nm[3] == 'a') ? dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, pr, op[2], 0u) : pr;
  } else if (!strcmp(nm, "v_add3_u32")) out_val = dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, op[0], op[1], 0u), op[2], 0u);
  else if (!strcmp(nm, "v_lshl_add_u32")) out_val = dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, op[0], dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, op[1], dxilConstI32(e->m, 31u), 0u), 0u), op[2], 0u);
  else if (!strcmp(nm, "v_add_lshl_u32")) out_val = dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, op[0], op[1], 0u), dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, op[2], dxilConstI32(e->m, 31u), 0u), 0u);
  else if (!strcmp(nm, "v_lshl_or_b32")) out_val = dxilBinop(e->m, DX_TY_I32, DX_BIN_OR, dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, op[0], dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, op[1], dxilConstI32(e->m, 31u), 0u), 0u), op[2], 0u);
  else if (!strcmp(nm, "v_and_or_b32")) out_val = dxilBinop(e->m, DX_TY_I32, DX_BIN_OR, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, op[0], op[1], 0u), op[2], 0u);
  else if (!strcmp(nm, "v_or3_b32")) out_val = dxilBinop(e->m, DX_TY_I32, DX_BIN_OR, dxilBinop(e->m, DX_TY_I32, DX_BIN_OR, op[0], op[1], 0u), op[2], 0u);
  else if (!strcmp(nm, "v_xor3_b32")) out_val = dxilBinop(e->m, DX_TY_I32, DX_BIN_XOR, dxilBinop(e->m, DX_TY_I32, DX_BIN_XOR, op[0], op[1], 0u), op[2], 0u);
  else if (!strcmp(nm, "v_xad_u32")) out_val = dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, dxilBinop(e->m, DX_TY_I32, DX_BIN_XOR, op[0], op[1], 0u), op[2], 0u);
  else if (!strcmp(nm, "v_bfe_u32") || !strcmp(nm, "v_bfe_i32")) {
    DxVal off = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, op[1], dxilConstI32(e->m, 31u), 0u);
    DxVal wid = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, op[2], dxilConstI32(e->m, 31u), 0u);
    out_val = dxCallTerI32(e, nm[6] == 'u' ? DXOP_UBFE : DXOP_IBFE, wid, off, op[0]);
  } else if (!strcmp(nm, "v_bfi_b32")) {
    out_val = dxilBinop(e->m, DX_TY_I32, DX_BIN_OR,
                        dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, op[0], op[1], 0u),
                        dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxilBinop(e->m, DX_TY_I32, DX_BIN_XOR, op[0], dxilConstI32(e->m, ~0u), 0u), op[2], 0u), 0u);
  } else if (!strcmp(nm, "v_bfm_b32")) {
    DxVal w = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, op[0], dxilConstI32(e->m, 31u), 0u);
    DxVal o = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, op[1], dxilConstI32(e->m, 31u), 0u);
    out_val = dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL,
                        dxilBinop(e->m, DX_TY_I32, DX_BIN_SUB, dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, dxilConstI32(e->m, 1u), w, 0u), dxilConstI32(e->m, 1u), 0u),
                        o, 0u);
  } else if (!strcmp(nm, "v_bcnt_u32_b32")) {
    out_val = dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, dxCallUnaryBits(e, DXOP_COUNTBITS, op[0]), op[1], 0u);
  } else if (!strcmp(nm, "v_alignbit_b32") || !strcmp(nm, "v_alignbyte_b32")) {
    dxilAddSfi0(e->m, DX_SFI_INT64_OPS);
    DxVal lo = dxilCast(e->m, DX_TY_I64, DX_CAST_ZEXT, op[1]);
    DxVal hi = dxilBinop(e->m, DX_TY_I64, DX_BIN_SHL, dxilCast(e->m, DX_TY_I64, DX_CAST_ZEXT, op[0]), dxilConstI64(e->m, 32ull), 0u);
    DxVal p = dxilBinop(e->m, DX_TY_I64, DX_BIN_OR, lo, hi, 0u);
    DxVal sh32 = !strcmp(nm, "v_alignbit_b32")
      ? dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, op[2], dxilConstI32(e->m, 31u), 0u)
      : dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, op[2], dxilConstI32(e->m, 3u), 0u), dxilConstI32(e->m, 3u), 0u);
    out_val = dxilCast(e->m, DX_TY_I32, DX_CAST_TRUNC, dxilBinop(e->m, DX_TY_I64, DX_BIN_LSHR, p, dxilCast(e->m, DX_TY_I64, DX_CAST_ZEXT, sh32), 0u));
  } else if (!strcmp(nm, "v_perm_b32")) {
    dxilAddSfi0(e->m, DX_SFI_INT64_OPS);
    DxVal x64 = dxilBinop(e->m, DX_TY_I64, DX_BIN_OR, dxilCast(e->m, DX_TY_I64, DX_CAST_ZEXT, op[1]),
                          dxilBinop(e->m, DX_TY_I64, DX_BIN_SHL, dxilCast(e->m, DX_TY_I64, DX_CAST_ZEXT, op[0]), dxilConstI64(e->m, 32ull), 0u), 0u);
    DxVal mff = dxilConstI32(e->m, 0xffu);
    DxVal b0 = dxEmitPerm1(e, op[0], op[1], x64, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, op[2], mff, 0u));
    DxVal b1 = dxEmitPerm1(e, op[0], op[1], x64, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, op[2], dxilConstI32(e->m, 8u), 0u), mff, 0u));
    DxVal b2 = dxEmitPerm1(e, op[0], op[1], x64, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, op[2], dxilConstI32(e->m, 16u), 0u), mff, 0u));
    DxVal b3 = dxEmitPerm1(e, op[0], op[1], x64, dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, op[2], dxilConstI32(e->m, 24u), 0u));
    out_val = dxilBinop(e->m, DX_TY_I32, DX_BIN_OR,
                        dxilBinop(e->m, DX_TY_I32, DX_BIN_OR, b0, dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, b1, dxilConstI32(e->m, 8u), 0u), 0u),
                        dxilBinop(e->m, DX_TY_I32, DX_BIN_OR, dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, b2, dxilConstI32(e->m, 16u), 0u),
                                                               dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, b3, dxilConstI32(e->m, 24u), 0u), 0u), 0u);
  } else if (!strcmp(nm, "v_sad_u32")) {
    DxVal gt = dxilCmp(e->m, DX_ICMP_UGT, op[0], op[1]);
    DxVal d = dxilSelect(e->m, DX_TY_I32, gt, dxilBinop(e->m, DX_TY_I32, DX_BIN_SUB, op[0], op[1], 0u), dxilBinop(e->m, DX_TY_I32, DX_BIN_SUB, op[1], op[0], 0u));
    out_val = dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, d, op[2], 0u);
  } else if (!strcmp(nm, "v_cndmask_b32")) {
    out_val = dxilSelect(e->m, DX_TY_I32, op[2], op[1], op[0]);
  }

  // --- Float 32 ---
  DxVal fres = DX_VAL_NONE;
  if (out_val == DX_VAL_NONE) {
    if (!strcmp(nm, "v_add_f32")) fres = dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_ADD, op[0], op[1], e->fp_fmf);
    else if (!strcmp(nm, "v_sub_f32")) fres = dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_SUB, op[0], op[1], e->fp_fmf);
    else if (!strcmp(nm, "v_subrev_f32")) fres = dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_SUB, op[1], op[0], e->fp_fmf);
    else if (!strcmp(nm, "v_mul_f32")) fres = dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_MUL, op[0], op[1], e->fp_fmf);
    else if (!strcmp(nm, "v_mul_legacy_f32")) fres = dxMulLegacyF32(e, op[0], op[1]);
    else if (!strcmp(nm, "v_fma_f32") || !strcmp(nm, "v_fmac_f32") || !strcmp(nm, "v_fmaak_f32"))
      fres = dxCallTerF32(e, DXOP_FMA, op[0], op[1], op[2]);
    else if (!strcmp(nm, "v_fmamk_f32"))
      fres = dxCallTerF32(e, DXOP_FMA, op[0], op[2], op[1]);
    else if (!strcmp(nm, "v_mad_f32") || !strcmp(nm, "v_mac_f32") ||
             !strcmp(nm, "v_madak_f32") || !strcmp(nm, "v_madmk_f32")) {
      int mk = !strcmp(nm, "v_madmk_f32");
      DxVal prod = dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_MUL, op[0], op[mk ? 2 : 1], e->fp_fmf);
      fres = dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_ADD, prod, op[mk ? 1 : 2], e->fp_fmf);
    }
    else if (!strcmp(nm, "v_mad_legacy_f32") || !strcmp(nm, "v_mac_legacy_f32"))
      fres = dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_ADD, dxMulLegacyF32(e, op[0], op[1]), op[2], e->fp_fmf);
    else if (!strcmp(nm, "v_min_f32")) fres = dxCallBinF32(e, DXOP_FMIN, op[0], op[1]);
    else if (!strcmp(nm, "v_max_f32")) fres = dxCallBinF32(e, DXOP_FMAX, op[0], op[1]);
    else if (!strcmp(nm, "v_min3_f32")) fres = dxCallBinF32(e, DXOP_FMIN, dxCallBinF32(e, DXOP_FMIN, op[0], op[1]), op[2]);
    else if (!strcmp(nm, "v_max3_f32")) fres = dxCallBinF32(e, DXOP_FMAX, dxCallBinF32(e, DXOP_FMAX, op[0], op[1]), op[2]);
    else if (!strcmp(nm, "v_med3_f32")) {
      DxVal ab = dxCallBinF32(e, DXOP_FMIN, op[0], op[1]);
      DxVal hi = dxCallBinF32(e, DXOP_FMAX, op[0], op[1]);
      DxVal med = dxCallBinF32(e, DXOP_FMAX, ab, dxCallBinF32(e, DXOP_FMIN, hi, op[2]));
      DxVal nan = dxilBinop(e->m, DX_TY_I1, DX_BIN_OR, dxilCmp(e->m, DX_FCMP_UNO, op[0], op[1]),
                            dxilCmp(e->m, DX_FCMP_UNO, op[2], op[2]), 0u);
      fres = dxilSelect(e->m, DX_TY_FLOAT, nan, dxCallBinF32(e, DXOP_FMIN, ab, op[2]), med);
    }
    else if (!strcmp(nm, "v_floor_f32")) fres = dxCallUnaryF32(e, DXOP_ROUND_NI, op[0]);
    else if (!strcmp(nm, "v_ceil_f32"))  fres = dxCallUnaryF32(e, DXOP_ROUND_PI, op[0]);
    else if (!strcmp(nm, "v_trunc_f32")) fres = dxCallUnaryF32(e, DXOP_ROUND_Z, op[0]);
    else if (!strcmp(nm, "v_rndne_f32")) fres = dxCallUnaryF32(e, DXOP_ROUND_NE, op[0]);
    else if (!strcmp(nm, "v_fract_f32")) fres = dxCallUnaryF32(e, DXOP_FRC, op[0]);
    else if (!strcmp(nm, "v_rcp_f32") || !strcmp(nm, "v_rcp_iflag_f32"))
      fres = dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_SDIV /* fdiv=4 */, dxilConstF32(e->m, 1.0f), op[0], e->exact_rcp ? 0u : e->fp_fmf);
    else if (!strcmp(nm, "v_rsq_f32"))  fres = dxCallUnaryF32(e, DXOP_RSQRT, op[0]);
    else if (!strcmp(nm, "v_sqrt_f32")) fres = dxCallUnaryF32(e, DXOP_SQRT, op[0]);
    else if (!strcmp(nm, "v_exp_f32"))  fres = dxCallUnaryF32(e, DXOP_EXP, op[0]);
    else if (!strcmp(nm, "v_log_f32"))  fres = dxCallUnaryF32(e, DXOP_LOG, op[0]);
    else if (!strcmp(nm, "v_sin_f32")) {
      DxVal rad = dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_MUL, dxCallUnaryF32(e, DXOP_FRC, op[0]), dxilConstF32(e->m, 6.283185307179586f), e->fp_fmf);
      fres = dxCallUnaryF32(e, DXOP_SIN, rad);
    } else if (!strcmp(nm, "v_cos_f32")) {
      DxVal rad = dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_MUL, dxCallUnaryF32(e, DXOP_FRC, op[0]), dxilConstF32(e->m, 6.283185307179586f), e->fp_fmf);
      fres = dxCallUnaryF32(e, DXOP_COS, rad);
    } else if (!strcmp(nm, "v_ldexp_f32")) {
      DxVal u = dxFromF32(e, op[0]);
      DxVal exp = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, u, dxilConstI32(e->m, 23u), 0u), dxilConstI32(e->m, 255u), 0u);
      DxVal cn = dxCallBinI32(e, DXOP_IMIN, dxCallBinI32(e, DXOP_IMAX, op[1], dxilConstI32(e->m, (uint32_t)-600)), dxilConstI32(e->m, 600u));
      DxVal k = dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, exp, cn, 0u);
      DxVal sgn = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, u, dxilConstI32(e->m, 0x80000000u), 0u);
      DxVal norm = dxilBinop(e->m, DX_TY_I32, DX_BIN_OR, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, u, dxilConstI32(e->m, 0x807fffffu), 0u),
                             dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, k, dxilConstI32(e->m, 23u), 0u), 0u);
      DxVal r1 = dxilSelect(e->m, DX_TY_I32, dxilCmp(e->m, DX_ICMP_SLE, k, dxilConstI32(e->m, 0u)), sgn, norm);
      DxVal r2 = dxilSelect(e->m, DX_TY_I32, dxilCmp(e->m, DX_ICMP_SGE, k, dxilConstI32(e->m, 255u)), dxilBinop(e->m, DX_TY_I32, DX_BIN_OR, sgn, dxilConstI32(e->m, 0x7f800000u), 0u), r1);
      DxVal r3 = dxilSelect(e->m, DX_TY_I32, dxilCmp(e->m, DX_ICMP_EQ, exp, dxilConstI32(e->m, 0u)), sgn, r2);
      DxVal r4 = dxilSelect(e->m, DX_TY_I32, dxilCmp(e->m, DX_ICMP_EQ, exp, dxilConstI32(e->m, 255u)), u, r3);
      fres = dxAsF32(e, r4);
    } else if (!strcmp(nm, "v_frexp_mant_f32")) {
      DxVal u = dxFromF32(e, op[0]);
      DxVal em = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, u, dxilConstI32(e->m, 0x7f800000u), 0u);
      DxVal sgn = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, u, dxilConstI32(e->m, 0x80000000u), 0u);
      DxVal norm = dxilBinop(e->m, DX_TY_I32, DX_BIN_OR, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, u, dxilConstI32(e->m, 0x807fffffu), 0u), dxilConstI32(e->m, 0x3f000000u), 0u);
      DxVal r1 = dxilSelect(e->m, DX_TY_I32, dxilCmp(e->m, DX_ICMP_EQ, em, dxilConstI32(e->m, 0u)), sgn, norm);
      fres = dxAsF32(e, dxilSelect(e->m, DX_TY_I32, dxilCmp(e->m, DX_ICMP_EQ, em, dxilConstI32(e->m, 0x7f800000u)), u, r1));
    } else if (!strcmp(nm, "v_cubeid_f32") || !strcmp(nm, "v_cubesc_f32") || !strcmp(nm, "v_cubetc_f32") || !strcmp(nm, "v_cubema_f32")) {
      DxVal x = op[0], y = op[1], z = op[2];
      DxVal ax = dxCallUnaryF32(e, DXOP_FABS, x), ay = dxCallUnaryF32(e, DXOP_FABS, y), az = dxCallUnaryF32(e, DXOP_FABS, z);
      DxVal zdom = dxilBinop(e->m, DX_TY_I1, DX_BIN_AND, dxilCmp(e->m, DX_FCMP_OGE, az, ax), dxilCmp(e->m, DX_FCMP_OGE, az, ay), 0u);
      DxVal ydom = dxilCmp(e->m, DX_FCMP_OGE, ay, ax);
      DxVal fz = dxilConstF32(e->m, 0.0f);
      DxVal xneg = dxilCmp(e->m, DX_FCMP_OLT, x, fz), yneg = dxilCmp(e->m, DX_FCMP_OLT, y, fz), zneg = dxilCmp(e->m, DX_FCMP_OLT, z, fz);
      DxVal nx = dxAsF32(e, dxilBinop(e->m, DX_TY_I32, DX_BIN_XOR, dxFromF32(e, x), dxilConstI32(e->m, 0x80000000u), 0u));
      DxVal ny = dxAsF32(e, dxilBinop(e->m, DX_TY_I32, DX_BIN_XOR, dxFromF32(e, y), dxilConstI32(e->m, 0x80000000u), 0u));
      DxVal nz = dxAsF32(e, dxilBinop(e->m, DX_TY_I32, DX_BIN_XOR, dxFromF32(e, z), dxilConstI32(e->m, 0x80000000u), 0u));
      if (!strcmp(nm, "v_cubeid_f32")) {
        DxVal cz = dxilSelect(e->m, DX_TY_FLOAT, zneg, dxilConstF32(e->m, 5.0f), dxilConstF32(e->m, 4.0f));
        DxVal cy = dxilSelect(e->m, DX_TY_FLOAT, yneg, dxilConstF32(e->m, 3.0f), dxilConstF32(e->m, 2.0f));
        DxVal cx = dxilSelect(e->m, DX_TY_FLOAT, xneg, dxilConstF32(e->m, 1.0f), dxilConstF32(e->m, 0.0f));
        fres = dxilSelect(e->m, DX_TY_FLOAT, zdom, cz, dxilSelect(e->m, DX_TY_FLOAT, ydom, cy, cx));
      } else if (!strcmp(nm, "v_cubesc_f32")) {
        DxVal cz = dxilSelect(e->m, DX_TY_FLOAT, zneg, nx, x);
        DxVal cx = dxilSelect(e->m, DX_TY_FLOAT, xneg, z, nz);
        fres = dxilSelect(e->m, DX_TY_FLOAT, zdom, cz, dxilSelect(e->m, DX_TY_FLOAT, ydom, x, cx));
      } else if (!strcmp(nm, "v_cubetc_f32")) {
        DxVal cy = dxilSelect(e->m, DX_TY_FLOAT, yneg, nz, z);
        fres = dxilSelect(e->m, DX_TY_FLOAT, zdom, ny, dxilSelect(e->m, DX_TY_FLOAT, ydom, cy, ny));
      } else {
        fres = dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_MUL, dxilConstF32(e->m, 2.0f),
                         dxilSelect(e->m, DX_TY_FLOAT, zdom, z, dxilSelect(e->m, DX_TY_FLOAT, ydom, y, x)), e->fp_fmf);
      }
    } else if (!strcmp(nm, "v_cvt_f32_u32")) fres = dxilCast(e->m, DX_TY_FLOAT, DX_CAST_UITOFP, op[0]);
    else if (!strcmp(nm, "v_cvt_f32_i32"))   fres = dxilCast(e->m, DX_TY_FLOAT, DX_CAST_SITOFP, op[0]);
    else if (!strcmp(nm, "v_cvt_f32_ubyte0")) fres = dxilCast(e->m, DX_TY_FLOAT, DX_CAST_UITOFP, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, op[0], dxilConstI32(e->m, 0xffu), 0u));
    else if (!strcmp(nm, "v_cvt_f32_ubyte1")) fres = dxilCast(e->m, DX_TY_FLOAT, DX_CAST_UITOFP, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, op[0], dxilConstI32(e->m, 8u), 0u), dxilConstI32(e->m, 0xffu), 0u));
    else if (!strcmp(nm, "v_cvt_f32_ubyte2")) fres = dxilCast(e->m, DX_TY_FLOAT, DX_CAST_UITOFP, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, op[0], dxilConstI32(e->m, 16u), 0u), dxilConstI32(e->m, 0xffu), 0u));
    else if (!strcmp(nm, "v_cvt_f32_ubyte3")) fres = dxilCast(e->m, DX_TY_FLOAT, DX_CAST_UITOFP, dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, op[0], dxilConstI32(e->m, 24u), 0u));
    else if (!strcmp(nm, "v_cvt_f32_f16")) fres = cvt_f32_h16 ? dxilCast(e->m, DX_TY_FLOAT, DX_CAST_FPEXT, op[0]) : dxF16ToF32(e, op[0]);
    if (fres != DX_VAL_NONE) out_val = dxFromF32(e, dxApplyFloatOutMods(e, fres, in->flags));
  }

  // --- Scalar Float 16 (native DX_TY_HALF when enabled & omod==0; f32 promotion fallback otherwise) ---
  if (out_val == DX_VAL_NONE && rt == 'h') {
    if (!strcmp(nm, "v_cvt_f16_f32")) {
      out_val = dxF32ToF16(e, dxApplyFloatOutMods(e, op[0], in->flags));
    } else if (use_h16) {
      DxVal h0 = op[0], h1 = (n >= 2u) ? op[1] : DX_VAL_NONE;
      DxVal h2 = (n >= 3u || !strcmp(nm, "v_fmac_f16")) ? op[2] : DX_VAL_NONE;
      DxVal hr = DX_VAL_NONE;
      if (!strcmp(nm, "v_add_f16")) hr = dxilBinop(e->m, DX_TY_HALF, DX_BIN_ADD, h0, h1, e->fp_fmf);
      else if (!strcmp(nm, "v_sub_f16")) hr = dxilBinop(e->m, DX_TY_HALF, DX_BIN_SUB, h0, h1, e->fp_fmf);
      else if (!strcmp(nm, "v_subrev_f16")) hr = dxilBinop(e->m, DX_TY_HALF, DX_BIN_SUB, h1, h0, e->fp_fmf);
      else if (!strcmp(nm, "v_mul_f16")) hr = dxilBinop(e->m, DX_TY_HALF, DX_BIN_MUL, h0, h1, e->fp_fmf);
      else if (!strcmp(nm, "v_fma_f16") || !strcmp(nm, "v_fmac_f16")) hr = dxCallTerF16(e, DXOP_FMAD, h0, h1, h2);
      else if (!strcmp(nm, "v_min_f16")) hr = dxCallBinF16(e, DXOP_FMIN, h0, h1);
      else if (!strcmp(nm, "v_max_f16")) hr = dxCallBinF16(e, DXOP_FMAX, h0, h1);
      else if (!strcmp(nm, "v_min3_f16")) hr = dxCallBinF16(e, DXOP_FMIN, dxCallBinF16(e, DXOP_FMIN, h0, h1), h2);
      else if (!strcmp(nm, "v_max3_f16")) hr = dxCallBinF16(e, DXOP_FMAX, dxCallBinF16(e, DXOP_FMAX, h0, h1), h2);
      else if (!strcmp(nm, "v_med3_f16")) hr = dxCallBinF16(e, DXOP_FMAX, dxCallBinF16(e, DXOP_FMIN, h0, h1), dxCallBinF16(e, DXOP_FMIN, dxCallBinF16(e, DXOP_FMAX, h0, h1), h2));
      else if (!strcmp(nm, "v_floor_f16")) hr = dxCallUnaryF16(e, DXOP_ROUND_NI, h0);
      else if (!strcmp(nm, "v_ceil_f16"))  hr = dxCallUnaryF16(e, DXOP_ROUND_PI, h0);
      else if (!strcmp(nm, "v_trunc_f16")) hr = dxCallUnaryF16(e, DXOP_ROUND_Z, h0);
      else if (!strcmp(nm, "v_rndne_f16")) hr = dxCallUnaryF16(e, DXOP_ROUND_NE, h0);
      else if (!strcmp(nm, "v_fract_f16")) hr = dxCallUnaryF16(e, DXOP_FRC, h0);
      else if (!strcmp(nm, "v_rcp_f16"))   hr = dxilBinop(e->m, DX_TY_HALF, DX_BIN_SDIV, dxilConstF16Bits(e->m, 0x3c00u), h0, e->fp_fmf);
      else if (!strcmp(nm, "v_rsq_f16"))   hr = dxCallUnaryF16(e, DXOP_RSQRT, h0);
      else if (!strcmp(nm, "v_sqrt_f16"))  hr = dxCallUnaryF16(e, DXOP_SQRT, h0);
      else if (!strcmp(nm, "v_exp_f16"))   hr = dxCallUnaryF16(e, DXOP_EXP, h0);
      else if (!strcmp(nm, "v_log_f16"))   hr = dxCallUnaryF16(e, DXOP_LOG, h0);
      if (hr != DX_VAL_NONE) out_val = dxHalfToI32(e, dxApplyHalfOutMods(e, hr, in->flags));
    } else {
      DxVal h0 = dxF16ToF32(e, op[0]);
      DxVal h1 = (n >= 2u) ? dxF16ToF32(e, op[1]) : DX_VAL_NONE;
      DxVal h2 = (n >= 3u || !strcmp(nm, "v_fmac_f16")) ? dxF16ToF32(e, op[2]) : DX_VAL_NONE;
      DxVal hr = DX_VAL_NONE;
      if (!strcmp(nm, "v_add_f16")) hr = dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_ADD, h0, h1, e->fp_fmf);
      else if (!strcmp(nm, "v_sub_f16")) hr = dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_SUB, h0, h1, e->fp_fmf);
      else if (!strcmp(nm, "v_subrev_f16")) hr = dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_SUB, h1, h0, e->fp_fmf);
      else if (!strcmp(nm, "v_mul_f16")) hr = dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_MUL, h0, h1, e->fp_fmf);
      else if (!strcmp(nm, "v_fma_f16") || !strcmp(nm, "v_fmac_f16")) hr = dxCallTerF32(e, DXOP_FMA, h0, h1, h2);
      else if (!strcmp(nm, "v_min_f16")) hr = dxCallBinF32(e, DXOP_FMIN, h0, h1);
      else if (!strcmp(nm, "v_max_f16")) hr = dxCallBinF32(e, DXOP_FMAX, h0, h1);
      else if (!strcmp(nm, "v_min3_f16")) hr = dxCallBinF32(e, DXOP_FMIN, dxCallBinF32(e, DXOP_FMIN, h0, h1), h2);
      else if (!strcmp(nm, "v_max3_f16")) hr = dxCallBinF32(e, DXOP_FMAX, dxCallBinF32(e, DXOP_FMAX, h0, h1), h2);
      else if (!strcmp(nm, "v_med3_f16")) hr = dxCallBinF32(e, DXOP_FMAX, dxCallBinF32(e, DXOP_FMIN, h0, h1), dxCallBinF32(e, DXOP_FMIN, dxCallBinF32(e, DXOP_FMAX, h0, h1), h2));
      else if (!strcmp(nm, "v_floor_f16")) hr = dxCallUnaryF32(e, DXOP_ROUND_NI, h0);
      else if (!strcmp(nm, "v_ceil_f16"))  hr = dxCallUnaryF32(e, DXOP_ROUND_PI, h0);
      else if (!strcmp(nm, "v_trunc_f16")) hr = dxCallUnaryF32(e, DXOP_ROUND_Z, h0);
      else if (!strcmp(nm, "v_rndne_f16")) hr = dxCallUnaryF32(e, DXOP_ROUND_NE, h0);
      else if (!strcmp(nm, "v_fract_f16")) hr = dxCallUnaryF32(e, DXOP_FRC, h0);
      else if (!strcmp(nm, "v_rcp_f16"))   hr = dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_SDIV, dxilConstF32(e->m, 1.0f), h0, e->fp_fmf);
      else if (!strcmp(nm, "v_rsq_f16"))   hr = dxCallUnaryF32(e, DXOP_RSQRT, h0);
      else if (!strcmp(nm, "v_sqrt_f16"))  hr = dxCallUnaryF32(e, DXOP_SQRT, h0);
      else if (!strcmp(nm, "v_exp_f16"))   hr = dxCallUnaryF32(e, DXOP_EXP, h0);
      else if (!strcmp(nm, "v_log_f16"))   hr = dxCallUnaryF32(e, DXOP_LOG, h0);
      else if (!strcmp(nm, "v_sin_f16"))   hr = dxCallUnaryF32(e, DXOP_SIN, dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_MUL, dxCallUnaryF32(e, DXOP_FRC, h0), dxilConstF32(e->m, 6.283185307179586f), e->fp_fmf));
      else if (!strcmp(nm, "v_cos_f16"))   hr = dxCallUnaryF32(e, DXOP_COS, dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_MUL, dxCallUnaryF32(e, DXOP_FRC, h0), dxilConstF32(e->m, 6.283185307179586f), e->fp_fmf));
      if (hr != DX_VAL_NONE) out_val = dxF32ToF16(e, dxApplyFloatOutMods(e, hr, in->flags));
    }
  }

  // --- Float -> Int / F16 pack ---
  if (out_val == DX_VAL_NONE) {
    if (!strcmp(nm, "v_cvt_u32_f32") || !strcmp(nm, "v_cvt_i32_f32")) {
      int sign = !strcmp(nm, "v_cvt_i32_f32");
      DxVal zero = dxilConstF32(e->m, 0.0f);
      DxVal lo = dxilConstF32(e->m, sign ? -0x1p31f : 0.0f);
      DxVal hi = dxilConstF32(e->m, sign ? 0x1p31f : 0x1p32f);
      DxVal ge = dxilCmp(e->m, DX_FCMP_OGE, op[0], hi);
      DxVal v = dxilSelect(e->m, DX_TY_FLOAT, dxilCmp(e->m, DX_FCMP_ORD, op[0], op[0]), op[0], zero);
      v = dxilSelect(e->m, DX_TY_FLOAT, dxilCmp(e->m, DX_FCMP_OLT, v, lo), lo, v);
      v = dxilSelect(e->m, DX_TY_FLOAT, ge, zero, v);
      DxVal i = dxilCast(e->m, DX_TY_I32, sign ? DX_CAST_FPTOSI : DX_CAST_FPTOUI, v);
      out_val = dxilSelect(e->m, DX_TY_I32, ge, dxilConstI32(e->m, sign ? 0x7fffffffu : 0xffffffffu), i);
    }
    else if (!strcmp(nm, "v_cvt_flr_i32_f32")) out_val = dxilCast(e->m, DX_TY_I32, DX_CAST_FPTOSI, dxCallUnaryF32(e, DXOP_ROUND_NI, op[0]));
    else if (!strcmp(nm, "v_cvt_rpi_i32_f32")) {
      DxVal f = dxCallUnaryF32(e, DXOP_ROUND_NI, dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_ADD, op[0], dxilConstF32(e->m, 0.5f), e->fp_fmf));
      out_val = dxilCast(e->m, DX_TY_I32, DX_CAST_FPTOSI, f);
    } else if (!strcmp(nm, "v_cvt_pkrtz_f16_f32")) {
      DxVal h0 = dxF32ToF16(e, op[0]), h1 = dxF32ToF16(e, op[1]);
      out_val = dxilBinop(e->m, DX_TY_I32, DX_BIN_OR,
                          dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, h0, dxilConstI32(e->m, 0xffffu), 0u),
                          dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, h1, dxilConstI32(e->m, 16u), 0u), 0u);
    } else if (!strcmp(nm, "v_pack_b32_f16")) {
      out_val = dxilBinop(e->m, DX_TY_I32, DX_BIN_OR,
                          dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, op[0], dxilConstI32(e->m, 0xffffu), 0u),
                          dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, op[1], dxilConstI32(e->m, 16u), 0u), 0u);
    } else if (!strcmp(nm, "v_cvt_pk_u16_u32")) {
      DxVal mx = dxilConstI32(e->m, 0xffffu);
      DxVal lo = dxCallBinI32(e, DXOP_UMIN, op[0], mx), hi = dxCallBinI32(e, DXOP_UMIN, op[1], mx);
      out_val = dxilBinop(e->m, DX_TY_I32, DX_BIN_OR, lo, dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, hi, dxilConstI32(e->m, 16u), 0u), 0u);
    } else if (!strcmp(nm, "v_cvt_pk_i16_i32")) {
      DxVal mn = dxilConstI32(e->m, (uint32_t)-32768), mx = dxilConstI32(e->m, 32767u);
      DxVal lo = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxCallBinI32(e, DXOP_IMIN, dxCallBinI32(e, DXOP_IMAX, op[0], mn), mx), dxilConstI32(e->m, 0xffffu), 0u);
      DxVal hi = dxCallBinI32(e, DXOP_IMIN, dxCallBinI32(e, DXOP_IMAX, op[1], mn), mx);
      out_val = dxilBinop(e->m, DX_TY_I32, DX_BIN_OR, lo, dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, hi, dxilConstI32(e->m, 16u), 0u), 0u);
    } else if (!strcmp(nm, "v_cvt_pknorm_u16_f32")) {
      DxVal s = dxilConstF32(e->m, 65535.0f);
      DxVal a0 = dxilCast(e->m, DX_TY_I32, DX_CAST_FPTOUI, dxCallUnaryF32(e, DXOP_ROUND_NE, dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_MUL, dxCallUnaryF32(e, DXOP_SATURATE, op[0]), s, e->fp_fmf)));
      DxVal a1 = dxilCast(e->m, DX_TY_I32, DX_CAST_FPTOUI, dxCallUnaryF32(e, DXOP_ROUND_NE, dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_MUL, dxCallUnaryF32(e, DXOP_SATURATE, op[1]), s, e->fp_fmf)));
      out_val = dxilBinop(e->m, DX_TY_I32, DX_BIN_OR, a0, dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, a1, dxilConstI32(e->m, 16u), 0u), 0u);
    } else if (!strcmp(nm, "v_cvt_pknorm_i16_f32")) {
      DxVal fm1 = dxilConstF32(e->m, -1.0f), fp1 = dxilConstF32(e->m, 1.0f), fz = dxilConstF32(e->m, 0.0f), sc = dxilConstF32(e->m, 32767.0f);
      DxVal c0 = dxilSelect(e->m, DX_TY_FLOAT, dxilCmp(e->m, DX_FCMP_UNO, op[0], op[0]), fz, dxCallBinF32(e, DXOP_FMIN, dxCallBinF32(e, DXOP_FMAX, op[0], fm1), fp1));
      DxVal c1 = dxilSelect(e->m, DX_TY_FLOAT, dxilCmp(e->m, DX_FCMP_UNO, op[1], op[1]), fz, dxCallBinF32(e, DXOP_FMIN, dxCallBinF32(e, DXOP_FMAX, op[1], fm1), fp1));
      DxVal a0 = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxilCast(e->m, DX_TY_I32, DX_CAST_FPTOSI, dxCallUnaryF32(e, DXOP_ROUND_NE, dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_MUL, c0, sc, e->fp_fmf))), dxilConstI32(e->m, 0xffffu), 0u);
      DxVal a1 = dxilCast(e->m, DX_TY_I32, DX_CAST_FPTOSI, dxCallUnaryF32(e, DXOP_ROUND_NE, dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_MUL, c1, sc, e->fp_fmf)));
      out_val = dxilBinop(e->m, DX_TY_I32, DX_BIN_OR, a0, dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, a1, dxilConstI32(e->m, 16u), 0u), 0u);
    } else if (!strcmp(nm, "v_cvt_pk_u8_f32")) {
      DxVal cl = dxCallBinF32(e, DXOP_FMIN, dxCallBinF32(e, DXOP_FMAX, op[0], dxilConstF32(e->m, 0.0f)), dxilConstF32(e->m, 255.0f));
      DxVal by = dxilCast(e->m, DX_TY_I32, DX_CAST_FPTOUI, dxCallUnaryF32(e, DXOP_ROUND_NE, cl));
      DxVal sh = dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, op[1], dxilConstI32(e->m, 3u), 0u), dxilConstI32(e->m, 3u), 0u);
      DxVal m  = dxilBinop(e->m, DX_TY_I32, DX_BIN_XOR, dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, dxilConstI32(e->m, 0xffu), sh, 0u), dxilConstI32(e->m, ~0u), 0u);
      out_val = dxilBinop(e->m, DX_TY_I32, DX_BIN_OR, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, op[2], m, 0u), dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, by, sh, 0u), 0u);
    }
  }

  if (out_val == DX_VAL_NONE) {
    dxFail(e, "unsupported VALU %s", nm);
    return dxilConstI32(e->m, 0u);
  }

  if (is16r) out_val = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, out_val, dxilConstI32(e->m, 0xffffu), 0u);
  if (is_sdwa && dstSel != 6u) {
    uint32_t lo = dstSel < 4u ? (8u * dstSel) : (dstSel == 5u ? 16u : 0u);
    uint32_t m = ((dstSel < 4u) ? 0xffu : 0xffffu) << lo;
    DxVal shifted = lo ? dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, out_val, dxilConstI32(e->m, lo), 0u) : out_val;
    shifted = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, shifted, dxilConstI32(e->m, m), 0u);
    if (dstUnused == 2u && has_old && n < in->nargs)
      return dxilBinop(e->m, DX_TY_I32, DX_BIN_OR, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxGetVal(e, av[n]), dxilConstI32(e->m, ~m), 0u), shifted, 0u);
    return shifted;
  }
  if (is16r && !is_sdwa && has_old && n < in->nargs) {
    DxVal old = dxGetVal(e, av[n]);
    if (opsel & 8u)
      return dxilBinop(e->m, DX_TY_I32, DX_BIN_OR, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, old, dxilConstI32(e->m, 0xffffu), 0u),
                       dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, out_val, dxilConstI32(e->m, 16u), 0u), 0u);
    return dxilBinop(e->m, DX_TY_I32, DX_BIN_OR, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, old, dxilConstI32(e->m, 0xffff0000u), 0u), out_val, 0u);
  }
  return out_val;
}

static DxVal dxGetLaneIdx(DxEmit *e);
static DxVal dxGetFlatTid(DxEmit *e);
static int   dxEnsureRodata(DxEmit *e);
enum { DX_FT_WIDTHS = 512, DX_FT_WORDS = 512 + 64 };
static void  dxFmtTable(uint32_t t[DX_FT_WORDS]);
static DxVal dxLoadRodataWordDyn(DxEmit *e, DxVal widx);

static int dxExecAlways(const DxEmit *e, V2Val exec_v, uint32_t v2_bb) {
  if (exec_v >= e->fn->nval || e->fn->val_bdd[exec_v] == BDD_NONE) return 0;
  BddId pb = e->fn->blocks[v2_bb].path_bdd;
  return (e->fn->val_bdd[exec_v] == BDD_TRUE ||
          (pb != BDD_NONE && bddImplies((BddTab *)&e->fn->bdd, pb, e->fn->val_bdd[exec_v])));
}

// ---- Wave B: Unified 40-bit guest memory band helpers (ResourceDescriptorHeap[2*view_rows + band]) ----
static V2Val dxCanonV2(const V2Func *fn, V2Val v) {
  for (unsigned step = 0u; step < 4u && v < fn->nval; step++) {
    uint32_t di = fn->def_inst[v];
    if (di >= fn->ninst) break;
    const V2Inst *in = &fn->insts[di];
    if ((in->kind == V2_OP_COPY || in->kind == V2_OP_BITCAST) && in->nargs >= 1u) {
      v = fn->args[in->arg_off];
      continue;
    }
    break;
  }
  return v;
}

static void dxUnpackBase64Key(const V2Func *fn, V2Val v, V2Val *out_lo, V2Val *out_hi) {
  v = dxCanonV2(fn, v);
  if (v < fn->nval && fn->def_inst[v] < fn->ninst) {
    const V2Inst *di = &fn->insts[fn->def_inst[v]];
    if (di->kind == V2_OP_PACK2 && di->nargs >= 2u) {
      *out_lo = dxCanonV2(fn, fn->args[di->arg_off]);
      *out_hi = dxCanonV2(fn, fn->args[di->arg_off + 1u]);
      return;
    }
  }
  *out_lo = v;
  *out_hi = V2_VAL_NONE;
}

// The 1 GB buffer of a 32-bit pointer that is read: the same number as the 64-bit way below, for every pointer.
//   second half of the address space (samplers): lo - slo < span, span = min(64 KB, 2^32 - slo), 0 without samplers
//   pointers below 4 KB stay in buffer 0
static DxVal dxLeanBand32(DxEmit *e, DxVal lo) {
  if (e->lean_span == DX_VAL_NONE) {
    DxVal hi[2] = { dxGetAddrHi0(e), dxGetAddrHi1(e) }, slo = dxGetSampLo(e), has = dxGetHasSamp(e);
    uint32_t saved_bb = dxilCurBlock(e->m);
    dxilSetBlock(e->m, e->prologue_bb);
    for (int k = 0; k < 2; k++)
      e->lean_hi4[k] = dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, hi[k], dxilConstI32(e->m, 0xffu), 0u), dxilConstI32(e->m, 2u), 0u);
    DxVal left = dxilBinop(e->m, DX_TY_I32, DX_BIN_SUB, dxilConstI32(e->m, 0u), slo, 0u);
    e->lean_span = dxilSelect(e->m, DX_TY_I32, has, dxCallBinI32(e, DXOP_UMIN, left, dxilConstI32(e->m, 0x10000u)), dxilConstI32(e->m, 0u));
    dxilSetBlock(e->m, saved_bb);
  }
  DxVal is_s = dxilCmp(e->m, DX_ICMP_ULT, dxilBinop(e->m, DX_TY_I32, DX_BIN_SUB, lo, dxGetSampLo(e), 0u), e->lean_span);
  DxVal b = dxilBinop(e->m, DX_TY_I32, DX_BIN_OR, dxilSelect(e->m, DX_TY_I32, is_s, e->lean_hi4[1], e->lean_hi4[0]),
                      dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, lo, dxilConstI32(e->m, 30u), 0u), 0u);
  return dxilSelect(e->m, DX_TY_I32, dxilCmp(e->m, DX_ICMP_ULT, lo, dxilConstI32(e->m, 0x1000u)), dxilConstI32(e->m, 0u), b);
}

static void dxGuestBandHandleEx(DxEmit *e, DxVal ea64, int is_write, int non_uniform, int is_raw32,
                                DxVal *out_h, DxVal *out_boff, DxVal *out_in_ap) {
  dxilAddSfi0(e->m, DX_SFI_INT64_OPS);
  DxVal ea40 = is_raw32 ? ea64 : dxilBinop(e->m, DX_TY_I64, DX_BIN_AND, ea64, dxilConstI64(e->m, 0xffffffffffull), 0u);
  DxVal ea_fin = ea40;
  DxVal band;
  if (!is_write && is_raw32 && (dxLean() & LEAN_BAND)) {
    DxVal lo = dxilCast(e->m, DX_TY_I32, DX_CAST_TRUNC, ea64);
    band = dxLeanBand32(e, lo);
    *out_boff = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, lo, dxilConstI32(e->m, 0x3fffffffu), 0u);
    if (out_in_ap) *out_in_ap = dxilConstI1(e->m, true);
    goto have_band;
  }
  if (!is_write) {
    DxVal lo32 = dxilCast(e->m, DX_TY_I32, DX_CAST_TRUNC, ea40);
    DxVal need_p;
    if (is_raw32) {
      need_p = dxilCmp(e->m, DX_ICMP_UGE, lo32, dxilConstI32(e->m, 0x1000u));
    } else {
      DxVal b0 = dxilCast(e->m, DX_TY_I32, DX_CAST_TRUNC,
                          dxilBinop(e->m, DX_TY_I64, DX_BIN_LSHR, ea40, dxilConstI64(e->m, 30ull), 0u));
      need_p = dxilBinop(e->m, DX_TY_I1, DX_BIN_AND,
                         dxilCmp(e->m, DX_ICMP_ULT, b0, dxilConstI32(e->m, 4u)),
                         dxilCmp(e->m, DX_ICMP_UGE, ea40, dxilConstI64(e->m, 0x1000ull)), 0u);
    }
    DxVal slo = dxGetSampLo(e);
    DxVal is_s = dxilBinop(e->m, DX_TY_I1, DX_BIN_AND, dxGetHasSamp(e),
                           dxilBinop(e->m, DX_TY_I1, DX_BIN_AND, dxilCmp(e->m, DX_ICMP_UGE, lo32, slo),
                                     dxilCmp(e->m, DX_ICMP_ULT, dxilBinop(e->m, DX_TY_I32, DX_BIN_SUB, lo32, slo, 0u),
                                             dxilConstI32(e->m, 0x10000u)), 0u), 0u);
    DxVal hi_sh = dxilSelect(e->m, DX_TY_I64, is_s, dxGetAddrHi1Sh(e), dxGetAddrHi0Sh(e));
    DxVal ea_p = dxilBinop(e->m, DX_TY_I64, DX_BIN_OR, ea40, hi_sh, 0u);
    ea_fin = dxilSelect(e->m, DX_TY_I64, need_p, ea_p, ea40);
    band = dxilCast(e->m, DX_TY_I32, DX_CAST_TRUNC,
                    dxilBinop(e->m, DX_TY_I64, DX_BIN_LSHR, ea_fin, dxilConstI64(e->m, 30ull), 0u));
    if (out_in_ap) *out_in_ap = dxilConstI1(e->m, true);
  } else {
    band = dxilCast(e->m, DX_TY_I32, DX_CAST_TRUNC,
                    dxilBinop(e->m, DX_TY_I64, DX_BIN_LSHR, ea40, dxilConstI64(e->m, 30ull), 0u));
    if (out_in_ap) {
      DxVal bsub = dxilBinop(e->m, DX_TY_I32, DX_BIN_SUB, band, dxilConstI32(e->m, 512u), 0u);
      *out_in_ap = dxilCmp(e->m, DX_ICMP_ULT, bsub, dxilConstI32(e->m, 508u));
    }
  }
  *out_boff = dxilCast(e->m, DX_TY_I32, DX_CAST_TRUNC,
                       dxilBinop(e->m, DX_TY_I64, DX_BIN_AND, ea_fin, dxilConstI64(e->m, 0x3fffffffull), 0u));
have_band:;
  DxVal hidx  = dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, dxGetBandBase(e), band, 0u);
  DxVal ch_args[4] = {
    dxilConstI32(e->m, DXOP_CREATE_HANDLE_HEAP), hidx,
    dxilConstI1(e->m, false), dxilConstI1(e->m, non_uniform != 0)
  };
  DxVal h0 = dxilCall(e->m, DX_FN_CREATE_HANDLE_HEAP, ch_args, 4u);
  DxVal ah_args[3] = {
    dxilConstI32(e->m, DXOP_ANNOTATE_HANDLE), h0,
    dxilConstResProps(e->m, DXRK_RAWBUF | (is_write ? DXRK_F_UAV : 0u), 0u)
  };
  *out_h = dxilCall(e->m, DX_FN_ANNOTATE_HANDLE, ah_args, 3u);
}

static void dxGuestBandHandle(DxEmit *e, DxVal ea64, int is_write, int non_uniform,
                              DxVal *out_h, DxVal *out_boff, DxVal *out_in_ap) {
  dxGuestBandHandleEx(e, ea64, is_write, non_uniform, 0, out_h, out_boff, out_in_ap);
}

static void dxGuestBandResolveCached(DxEmit *e, V2Val k_lo, V2Val k_hi, V2Val k_dyn, int32_t off,
                                     int is_write, int non_uniform, uint8_t key_kind,
                                     DxVal ea_actual,
                                     DxVal *out_h, DxVal *out_boff, DxVal *out_in_ap) {
  int is_raw32 = (key_kind == 1u);
  uint32_t cur_bb = dxilCurBlock(e->m);
  if (e->band_cache_bb != cur_bb) {
    e->band_cache_bb = cur_bb;
    e->band_cache_n = 0u;
    e->band_cache_next = 0u;
  }
  for (uint32_t i = 0; i < e->band_cache_n; i++) {
    if (e->band_cache[i].is_write == (uint8_t)is_write &&
        e->band_cache[i].key_kind == key_kind &&
        (e->band_cache[i].non_uniform || !non_uniform) &&
        e->band_cache[i].k_lo == k_lo &&
        e->band_cache[i].k_hi == k_hi &&
        e->band_cache[i].k_dyn == k_dyn &&
        e->band_cache[i].off == off) {
      *out_h = e->band_cache[i].h;
      *out_boff = e->band_cache[i].boff;
      if (out_in_ap) *out_in_ap = e->band_cache[i].in_ap;
      return;
    }
  }
  // Translate the effective address, including the first access in a block.
  // Band padding cannot cover changes in pointer widening, sampler selection,
  // 32-bit wrap or write permission. Only identical offsets can share a hit.
  DxVal h = DX_VAL_NONE, boff0 = DX_VAL_NONE, in_ap = DX_VAL_NONE;
  dxGuestBandHandleEx(e, ea_actual, is_write, non_uniform, is_raw32, &h, &boff0, &in_ap);
  uint32_t slot = (e->band_cache_n < 16u) ? e->band_cache_n++ : (e->band_cache_next++ & 15u);
  e->band_cache[slot].is_write    = (uint8_t)is_write;
  e->band_cache[slot].non_uniform = (uint8_t)(non_uniform != 0);
  e->band_cache[slot].key_kind    = key_kind;
  e->band_cache[slot].k_lo        = k_lo;
  e->band_cache[slot].k_hi        = k_hi;
  e->band_cache[slot].k_dyn       = k_dyn;
  e->band_cache[slot].off         = off;
  e->band_cache[slot].h           = h;
  e->band_cache[slot].boff        = boff0;
  e->band_cache[slot].in_ap       = in_ap;
  *out_h = h;
  *out_boff = boff0;
  if (out_in_ap) *out_in_ap = in_ap;
}

static void dxGuestRawLoadAt(DxEmit *e, DxVal h, DxVal boff, DxVal ea64_ro, unsigned cnt, DxVal *out_parts) {
  DxVal boff_a = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, boff, dxilConstI32(e->m, ~3u), 0u);
  DxVal u = dxilConstUndef(e->m, DX_TY_I32);
  for (unsigned k = 0; k < cnt; k += 4u) {
    unsigned n = (cnt - k >= 4u) ? 4u : (cnt - k);
    DxVal ok = k ? dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, boff_a, dxilConstI32(e->m, k * 4u), 0u) : boff_a;
    DxVal a[6] = { dxilConstI32(e->m, DXOP_RAW_BUF_LOAD), h, ok, u, dxilConstI8(e->m, (uint8_t)((1u << n) - 1u)), dxilConstI32(e->m, 4u) };
    DxVal r = dxilCall(e->m, DX_FN_RAW_BUF_LOAD_I32, a, 6u);
    for (unsigned j = 0; j < n; j++) out_parts[k + j] = dxilExtract(e->m, DX_TY_I32, r, j);
  }
  if (e->fn->has_getpc && e->fn->c->p->words > 0u && dxEnsureRodata(e)) {
    DxVal tag = dxilBinop(e->m, DX_TY_I64, DX_BIN_AND,
                          dxilBinop(e->m, DX_TY_I64, DX_BIN_LSHR, ea64_ro, dxilConstI64(e->m, 40ull), 0u),
                          dxilConstI64(e->m, 0xffull), 0u);
    DxVal is_ro = dxilCmp(e->m, DX_ICMP_EQ, tag, dxilConstI64(e->m, 0xc5ull));
    DxVal w0 = dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, dxilCast(e->m, DX_TY_I32, DX_CAST_TRUNC, ea64_ro), dxilConstI32(e->m, 2u), 0u);
    for (unsigned k = 0; k < cnt; k++) {
      DxVal wi = k ? dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, w0, dxilConstI32(e->m, k), 0u) : w0;
      DxVal rw = dxLoadRodataWordDyn(e, wi);
      out_parts[k] = dxilSelect(e->m, DX_TY_I32, is_ro, rw, out_parts[k]);
    }
  }
}

static void dxGuestRawLoad(DxEmit *e, DxVal ea64, unsigned cnt, int non_uniform, DxVal *out_parts) {
  DxVal h = DX_VAL_NONE, boff = DX_VAL_NONE;
  dxGuestBandHandle(e, ea64, 0, non_uniform, &h, &boff, NULL);
  dxGuestRawLoadAt(e, h, boff, ea64, cnt, out_parts);
}

static DxVal dxGuestSubLoadAt(DxEmit *e, DxVal h, DxVal boff, DxVal ea64_ro, int wide, int sgn) {
  DxVal w0;
  dxGuestRawLoadAt(e, h, boff, ea64_ro, 1u, &w0);
  DxVal sh = dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL,
                       dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, boff, dxilConstI32(e->m, wide ? 2u : 3u), 0u),
                       dxilConstI32(e->m, 3u), 0u);
  DxVal x = dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, w0, sh, 0u);
  if (sgn) {
    DxVal sc = dxilConstI32(e->m, wide ? 16u : 24u);
    return dxilBinop(e->m, DX_TY_I32, DX_BIN_ASHR, dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, x, sc, 0u), sc, 0u);
  }
  return dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, x, dxilConstI32(e->m, wide ? 0xffffu : 0xffu), 0u);
}

static DxVal dxGuestSubLoad(DxEmit *e, DxVal ea64, int wide, int sgn, int non_uniform) {
  DxVal h = DX_VAL_NONE, boff = DX_VAL_NONE;
  dxGuestBandHandle(e, ea64, 0, non_uniform, &h, &boff, NULL);
  return dxGuestSubLoadAt(e, h, boff, ea64, wide, sgn);
}

static void dxRawSubStoreInBlock(DxEmit *e, DxVal h, DxVal byte_off, DxVal val, int is16) {
  DxVal u32 = dxilConstUndef(e->m, DX_TY_I32);
  if (is16) {
    dxilAddSfi0(e->m, DX_SFI_NATIVE_16BIT);
    DxVal v16 = dxilCast(e->m, DX_TY_I16, DX_CAST_TRUNC, val);
    DxVal u16 = dxilConstUndef(e->m, DX_TY_I16);
    DxVal off2 = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, byte_off, dxilConstI32(e->m, ~1u), 0u);
    DxVal a[10] = {
      dxilConstI32(e->m, DXOP_RAW_BUF_STORE), h, off2, u32,
      v16, u16, u16, u16, dxilConstI8(e->m, 1u), dxilConstI32(e->m, 2u)
    };
    dxilCall(e->m, DX_FN_RAW_BUF_STORE_I16, a, 10u);
  } else {
    DxVal v8 = dxilCast(e->m, DX_TY_I8, DX_CAST_TRUNC, val);
    DxVal u8 = dxilConstUndef(e->m, DX_TY_I8);
    DxVal a[10] = {
      dxilConstI32(e->m, DXOP_RAW_BUF_STORE), h, byte_off, u32,
      v8, u8, u8, u8, dxilConstI8(e->m, 1u), dxilConstI32(e->m, 1u)
    };
    dxilCall(e->m, DX_FN_RAW_BUF_STORE_I8, a, 10u);
  }
}

static void dxGuestRawStoreAt(DxEmit *e, DxVal h, DxVal boff, DxVal in_ap, const DxVal *vals, unsigned cnt,
                              V2Val exec_v, DxVal extra_cond, uint32_t v2_bb) {
  uint32_t pre_bb = dxilCurBlock(e->m);
  DxVal cond = in_ap;
  if (!dxExecAlways(e, exec_v, v2_bb)) cond = dxilBinop(e->m, DX_TY_I1, DX_BIN_AND, dxGetVal(e, exec_v), cond, 0u);
  if (extra_cond != DX_VAL_NONE) cond = dxilBinop(e->m, DX_TY_I1, DX_BIN_AND, cond, extra_cond, 0u);
  uint32_t st_bb = dxilAddBlock(e->m), cont_bb = dxilAddBlock(e->m);
  dxilCondBr(e->m, cond, st_bb, cont_bb);
  dxilSetBlock(e->m, st_bb);
  DxVal u = dxilConstUndef(e->m, DX_TY_I32);
  DxVal boff_a = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, boff, dxilConstI32(e->m, ~3u), 0u);
  DxVal dv[4] = { u, u, u, u };
  for (unsigned k = 0; k < cnt && k < 4u; k++) dv[k] = vals[k];
  DxVal a[10] = {
    dxilConstI32(e->m, DXOP_RAW_BUF_STORE), h, boff_a, u,
    dv[0], dv[1], dv[2], dv[3], dxilConstI8(e->m, (uint8_t)((1u << cnt) - 1u)), dxilConstI32(e->m, 4u)
  };
  dxilCall(e->m, DX_FN_RAW_BUF_STORE_I32, a, 10u);
  dxilBr(e->m, cont_bb);
  dxilSetBlock(e->m, cont_bb);
  e->blk_exit[v2_bb] = cont_bb;
  // pre_bb strictly dominates cont_bb, so band cache entries from pre_bb remain valid in cont_bb.
  if (e->band_cache_bb == pre_bb) e->band_cache_bb = cont_bb;
}

static void dxGuestRawStore(DxEmit *e, DxVal ea64, const DxVal *vals, unsigned cnt, int non_uniform,
                            V2Val exec_v, DxVal extra_cond, uint32_t v2_bb) {
  DxVal h = DX_VAL_NONE, boff = DX_VAL_NONE, in_ap = DX_VAL_NONE;
  dxGuestBandHandle(e, ea64, 1, non_uniform, &h, &boff, &in_ap);
  dxGuestRawStoreAt(e, h, boff, in_ap, vals, cnt, exec_v, extra_cond, v2_bb);
}

static void dxGuestSubStoreAt(DxEmit *e, DxVal h, DxVal boff, DxVal in_ap, DxVal val, int is16,
                              V2Val exec_v, DxVal extra_cond, uint32_t v2_bb) {
  uint32_t pre_bb = dxilCurBlock(e->m);
  DxVal cond = in_ap;
  if (!dxExecAlways(e, exec_v, v2_bb)) cond = dxilBinop(e->m, DX_TY_I1, DX_BIN_AND, dxGetVal(e, exec_v), cond, 0u);
  if (extra_cond != DX_VAL_NONE) cond = dxilBinop(e->m, DX_TY_I1, DX_BIN_AND, cond, extra_cond, 0u);
  uint32_t st_bb = dxilAddBlock(e->m), cont_bb = dxilAddBlock(e->m);
  dxilCondBr(e->m, cond, st_bb, cont_bb);
  dxilSetBlock(e->m, st_bb);
  dxRawSubStoreInBlock(e, h, boff, val, is16);
  dxilBr(e->m, cont_bb);
  dxilSetBlock(e->m, cont_bb);
  e->blk_exit[v2_bb] = cont_bb;
  if (e->band_cache_bb == pre_bb) e->band_cache_bb = cont_bb;
}

static void dxGuestSubStore(DxEmit *e, DxVal ea64, DxVal val, int is16, int non_uniform,
                            V2Val exec_v, DxVal extra_cond, uint32_t v2_bb) {
  DxVal h = DX_VAL_NONE, boff = DX_VAL_NONE, in_ap = DX_VAL_NONE;
  dxGuestBandHandle(e, ea64, 1, non_uniform, &h, &boff, &in_ap);
  dxGuestSubStoreAt(e, h, boff, in_ap, val, is16, exec_v, extra_cond, v2_bb);
}

static int dxMapAtomicOp(const char *aop, uint32_t *dx_aop, int *is_cas, int *is_sub) {
  *is_cas = !strcmp(aop, "cmpswap");
  *is_sub = !strcmp(aop, "sub");
  *dx_aop = UINT32_MAX;
  if (!strcmp(aop, "add") || *is_sub) *dx_aop = 0u;
  else if (!strcmp(aop, "and"))  *dx_aop = 1u;
  else if (!strcmp(aop, "or"))   *dx_aop = 2u;
  else if (!strcmp(aop, "xor"))  *dx_aop = 3u;
  else if (!strcmp(aop, "smin")) *dx_aop = 4u;
  else if (!strcmp(aop, "smax")) *dx_aop = 5u;
  else if (!strcmp(aop, "umin")) *dx_aop = 6u;
  else if (!strcmp(aop, "umax")) *dx_aop = 7u;
  else if (!strcmp(aop, "swap")) *dx_aop = 8u;
  else if (!strcmp(aop, "fmin")) *dx_aop = 100u;
  else if (!strcmp(aop, "fmax")) *dx_aop = 101u;
  else if (!*is_cas) return 0;
  return 1;
}

static DxVal dxRawAtomicInBlock(DxEmit *e, DxVal h, DxVal boff_a, uint32_t dx_aop, int is_cas,
                                DxVal val0, DxVal val1, uint32_t *out_exit_bb) {
  DxVal u = dxilConstUndef(e->m, DX_TY_I32);
  if (dx_aop == 100u || dx_aop == 101u) {
    uint32_t ent_bb = dxilCurBlock(e->m);
    DxVal la[6] = { dxilConstI32(e->m, DXOP_RAW_BUF_LOAD), h, boff_a, u, dxilConstI8(e->m, 1u), dxilConstI32(e->m, 4u) };
    DxVal init_old = dxilExtract(e->m, DX_TY_I32, dxilCall(e->m, DX_FN_RAW_BUF_LOAD_I32, la, 6u), 0u);
    uint32_t loop_bb = dxilAddBlock(e->m), done_bb = dxilAddBlock(e->m);
    dxilBr(e->m, loop_bb);
    dxilSetBlock(e->m, loop_bb);
    DxVal cur = dxilPhi(e->m, DX_TY_I32);
    DxVal nf = dxCallBinF32(e, (dx_aop == 100u) ? DXOP_FMIN : DXOP_FMAX, dxAsF32(e, cur), dxAsF32(e, val0));
    DxVal nu = dxFromF32(e, nf);
    DxVal ca[7] = { dxilConstI32(e->m, DXOP_ATOMIC_CMPXCHG), h, boff_a, u, u, cur, nu };
    DxVal prev = dxilCall(e->m, DX_FN_ATOMIC_CMPXCHG_I32, ca, 7u);
    dxilPhiAdd(e->m, cur, init_old, ent_bb);
    dxilPhiAdd(e->m, cur, prev, loop_bb);
    dxilCondBr(e->m, dxilCmp(e->m, DX_ICMP_EQ, prev, cur), done_bb, loop_bb);
    dxilSetBlock(e->m, done_bb);
    *out_exit_bb = done_bb;
    return prev;
  }
  *out_exit_bb = dxilCurBlock(e->m);
  if (is_cas) {
    DxVal a[7] = { dxilConstI32(e->m, DXOP_ATOMIC_CMPXCHG), h, boff_a, u, u, val1, val0 };
    return dxilCall(e->m, DX_FN_ATOMIC_CMPXCHG_I32, a, 7u);
  }
  DxVal a[7] = { dxilConstI32(e->m, DXOP_ATOMIC_BINOP), h, dxilConstI32(e->m, dx_aop), boff_a, u, u, val0 };
  return dxilCall(e->m, DX_FN_ATOMIC_BINOP_I32, a, 7u);
}

static void dxGuestRawAtomic(DxEmit *e, DxVal ea64, uint32_t dx_aop, int is_cas, int is_sub,
                             DxVal val0, DxVal val1, int non_uniform, V2Val exec_v, DxVal extra_cond,
                             int has_ret, V2Val dst_v, uint32_t v2_bb) {
  DxVal h = DX_VAL_NONE, boff = DX_VAL_NONE, in_ap = DX_VAL_NONE;
  dxGuestBandHandle(e, ea64, 1, non_uniform, &h, &boff, &in_ap);
  if (is_sub) val0 = dxilBinop(e->m, DX_TY_I32, DX_BIN_SUB, dxilConstI32(e->m, 0u), val0, 0u);
  DxVal cond = in_ap;
  if (!dxExecAlways(e, exec_v, v2_bb)) cond = dxilBinop(e->m, DX_TY_I1, DX_BIN_AND, dxGetVal(e, exec_v), cond, 0u);
  if (extra_cond != DX_VAL_NONE) cond = dxilBinop(e->m, DX_TY_I1, DX_BIN_AND, cond, extra_cond, 0u);
  uint32_t pre_bb = dxilCurBlock(e->m);
  uint32_t op_bb = dxilAddBlock(e->m), cont_bb = dxilAddBlock(e->m);
  dxilCondBr(e->m, cond, op_bb, cont_bb);
  dxilSetBlock(e->m, op_bb);
  DxVal boff_a = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, boff, dxilConstI32(e->m, ~3u), 0u);
  uint32_t exit_bb = op_bb;
  DxVal res = dxRawAtomicInBlock(e, h, boff_a, dx_aop, is_cas, val0, val1, &exit_bb);
  dxilBr(e->m, cont_bb);
  dxilSetBlock(e->m, cont_bb);
  e->blk_exit[v2_bb] = cont_bb;
  if (has_ret && dst_v < e->fn->nval) {
    DxVal phi = dxilPhi(e->m, DX_TY_I32);
    dxilPhiAdd(e->m, phi, res, exit_bb);
    dxilPhiAdd(e->m, phi, dxilConstI32(e->m, 0u), pre_bb);
    e->vmap[dst_v] = phi;
  }
}

// Exact AMD V# buffer address + bounds decode (matches memory.metal g_buf_in)
typedef struct {
  DxVal at64;
  DxVal room;
  DxVal first;
  DxVal step;
  DxVal is_swiz;
} DxBufInfo;

static DxBufInfo dxDecodeBufDesc(DxEmit *e, const DxVal w[4], DxVal vidx, DxVal voff, DxVal soff, uint32_t imm_off) {
  dxilAddSfi0(e->m, DX_SFI_INT64_OPS);
  DxVal c0 = dxilConstI32(e->m, 0u), c1 = dxilConstI32(e->m, 1u), c2 = dxilConstI32(e->m, 2u), c3 = dxilConstI32(e->m, 3u);
  DxVal off = imm_off ? dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, voff, dxilConstI32(e->m, imm_off), 0u) : voff;
  DxVal stride = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, w[1], dxilConstI32(e->m, 16u), 0u), dxilConstI32(e->m, 0x3fffu), 0u);
  DxVal oob = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, w[3], dxilConstI32(e->m, 28u), 0u), c3, 0u);
  DxVal is_swiz = dxilCmp(e->m, DX_ICMP_NE, dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, w[1], dxilConstI32(e->m, 31u), 0u), c0);
  DxVal add_tid = dxilCmp(e->m, DX_ICMP_NE, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, w[3], dxilConstI32(e->m, 1u << 23), 0u), c0);
  DxVal lane = (!e->is_pixel && e->fn->c->p->stage != GPU_VERTEX && e->fn->wave64)
    ? dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxGetFlatTid(e), dxilConstI32(e->m, 63u), 0u)
    : dxGetLaneIdx(e);
  DxVal idx = dxilSelect(e->m, DX_TY_I32, add_tid, dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, vidx, lane, 0u), vidx);

  DxVal in_idx = dxilCmp(e->m, DX_ICMP_ULT, idx, w[2]);
  DxVal n_rem = dxilSelect(e->m, DX_TY_I32, dxilCmp(e->m, DX_ICMP_UGE, w[2], soff),
                           dxilBinop(e->m, DX_TY_I32, DX_BIN_SUB, w[2], soff, 0u), c0);
  DxVal in_st = dxilBinop(e->m, DX_TY_I1, DX_BIN_AND, in_idx, dxilCmp(e->m, DX_ICMP_ULT, off, stride), 0u);
  DxVal s_sub = dxilBinop(e->m, DX_TY_I32, DX_BIN_SUB, stride, off, 0u);
  DxVal r_oob0 = dxilSelect(e->m, DX_TY_I32, in_st,
                            dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, s_sub, c3, 0u), dxilConstI32(e->m, ~3u), 0u), c0);
  DxVal r_oob1 = dxilSelect(e->m, DX_TY_I32, in_idx, dxilConstI32(e->m, ~0u), c0);
  DxVal r_oob2 = dxilSelect(e->m, DX_TY_I32, dxilCmp(e->m, DX_ICMP_NE, w[2], c0), dxilConstI32(e->m, ~0u), c0);
  DxVal sw_st  = dxilBinop(e->m, DX_TY_I1, DX_BIN_AND, is_swiz, dxilCmp(e->m, DX_ICMP_NE, stride, c0), 0u);
  DxVal r_oob3_s = dxilSelect(e->m, DX_TY_I32, in_st, s_sub, c0);
  DxVal r_oob3_l = dxilSelect(e->m, DX_TY_I32, dxilCmp(e->m, DX_ICMP_ULT, off, n_rem), dxilBinop(e->m, DX_TY_I32, DX_BIN_SUB, n_rem, off, 0u), c0);
  DxVal r_oob3 = dxilSelect(e->m, DX_TY_I32, sw_st, r_oob3_s, r_oob3_l);
  DxVal r01 = dxilSelect(e->m, DX_TY_I32, dxilCmp(e->m, DX_ICMP_EQ, oob, c0), r_oob0, r_oob1);
  DxVal r23 = dxilSelect(e->m, DX_TY_I32, dxilCmp(e->m, DX_ICMP_EQ, oob, c2), r_oob2, r_oob3);
  DxVal room = dxilSelect(e->m, DX_TY_I32, dxilCmp(e->m, DX_ICMP_ULT, oob, c2), r01, r23);
  DxVal first = dxilBinop(e->m, DX_TY_I1, DX_BIN_AND, dxilCmp(e->m, DX_ICMP_EQ, oob, c0), dxilCmp(e->m, DX_ICMP_NE, room, c0), 0u);

  DxVal hi16 = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, w[1], dxilConstI32(e->m, 0xffffu), 0u);
  DxVal base64 = dxilBinop(e->m, DX_TY_I64, DX_BIN_OR, dxilCast(e->m, DX_TY_I64, DX_CAST_ZEXT, w[0]),
                           dxilBinop(e->m, DX_TY_I64, DX_BIN_SHL, dxilCast(e->m, DX_TY_I64, DX_CAST_ZEXT, hi16), dxilConstI64(e->m, 32ull), 0u), 0u);
  base64 = dxilBinop(e->m, DX_TY_I64, DX_BIN_ADD, base64, dxilCast(e->m, DX_TY_I64, DX_CAST_ZEXT, soff), 0u);
  DxVal lin_add = dxilBinop(e->m, DX_TY_I64, DX_BIN_ADD,
                            dxilBinop(e->m, DX_TY_I64, DX_BIN_MUL, dxilCast(e->m, DX_TY_I64, DX_CAST_ZEXT, idx), dxilCast(e->m, DX_TY_I64, DX_CAST_ZEXT, stride), 0u),
                            dxilCast(e->m, DX_TY_I64, DX_CAST_ZEXT, off), 0u);
  // Swizzled address
  DxVal k = dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, c3, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, w[3], dxilConstI32(e->m, 21u), 0u), c3, 0u), 0u);
  DxVal kmask = dxilBinop(e->m, DX_TY_I32, DX_BIN_SUB, dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, c1, k, 0u), c1, 0u);
  DxVal low = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, idx, kmask, 0u);
  DxVal idx_hi = dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, idx, k, 0u);
  DxVal sw_hi = dxilBinop(e->m, DX_TY_I64, DX_BIN_ADD,
                          dxilBinop(e->m, DX_TY_I64, DX_BIN_MUL, dxilCast(e->m, DX_TY_I64, DX_CAST_ZEXT, idx_hi), dxilCast(e->m, DX_TY_I64, DX_CAST_ZEXT, stride), 0u),
                          dxilCast(e->m, DX_TY_I64, DX_CAST_ZEXT, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, off, dxilConstI32(e->m, ~3u), 0u)), 0u);
  DxVal sw_lo = dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, low, c2, 0u), dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, off, c3, 0u), 0u);
  DxVal sw_add = dxilBinop(e->m, DX_TY_I64, DX_BIN_ADD,
                           dxilBinop(e->m, DX_TY_I64, DX_BIN_SHL, sw_hi, dxilCast(e->m, DX_TY_I64, DX_CAST_ZEXT, k), 0u),
                           dxilCast(e->m, DX_TY_I64, DX_CAST_ZEXT, sw_lo), 0u);
  DxVal at64 = dxilBinop(e->m, DX_TY_I64, DX_BIN_ADD, base64, dxilSelect(e->m, DX_TY_I64, is_swiz, sw_add, lin_add), 0u);
  DxVal step = dxilSelect(e->m, DX_TY_I32, is_swiz, dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, dxilConstI32(e->m, 4u), k, 0u), dxilConstI32(e->m, 4u));
  return (DxBufInfo){ .at64 = at64, .room = room, .first = first, .step = step, .is_swiz = is_swiz };
}

// The same with a scale that is a value (LEAN_TABLE). Apart, because the order in which constants are made decides the bytes of every other program.
static DxVal dxPackUnormV(DxEmit *e, DxVal u32_f, DxVal scale) {
  DxVal f = dxAsF32(e, u32_f);
  DxVal is_nan = dxilCmp(e->m, DX_FCMP_UNO, f, f);
  DxVal cl = dxilSelect(e->m, DX_TY_FLOAT, is_nan, dxilConstF32(e->m, 0.0f), dxCallUnaryF32(e, DXOP_SATURATE, f));
  return dxilCast(e->m, DX_TY_I32, DX_CAST_FPTOUI, dxCallUnaryF32(e, DXOP_ROUND_NE, dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_MUL, cl, scale, 0u)));
}
static DxVal dxPackUnorm(DxEmit *e, DxVal u32_f, float scale) {
  DxVal f = dxAsF32(e, u32_f);
  DxVal is_nan = dxilCmp(e->m, DX_FCMP_UNO, f, f);
  DxVal cl = dxilSelect(e->m, DX_TY_FLOAT, is_nan, dxilConstF32(e->m, 0.0f), dxCallUnaryF32(e, DXOP_SATURATE, f));
  return dxilCast(e->m, DX_TY_I32, DX_CAST_FPTOUI, dxCallUnaryF32(e, DXOP_ROUND_NE, dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_MUL, cl, dxilConstF32(e->m, scale), 0u)));
}
static DxVal dxPackSnormV(DxEmit *e, DxVal u32_f, DxVal scale) {
  DxVal f = dxAsF32(e, u32_f);
  DxVal is_nan = dxilCmp(e->m, DX_FCMP_UNO, f, f);
  DxVal cl = dxilSelect(e->m, DX_TY_FLOAT, is_nan, dxilConstF32(e->m, 0.0f),
                        dxCallBinF32(e, DXOP_FMIN, dxCallBinF32(e, DXOP_FMAX, f, dxilConstF32(e->m, -1.0f)), dxilConstF32(e->m, 1.0f)));
  return dxilCast(e->m, DX_TY_I32, DX_CAST_FPTOSI, dxCallUnaryF32(e, DXOP_ROUND_NE, dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_MUL, cl, scale, 0u)));
}
static DxVal dxPackSnorm(DxEmit *e, DxVal u32_f, float scale) {
  DxVal f = dxAsF32(e, u32_f);
  DxVal is_nan = dxilCmp(e->m, DX_FCMP_UNO, f, f);
  DxVal cl = dxilSelect(e->m, DX_TY_FLOAT, is_nan, dxilConstF32(e->m, 0.0f),
                        dxCallBinF32(e, DXOP_FMIN, dxCallBinF32(e, DXOP_FMAX, f, dxilConstF32(e->m, -1.0f)), dxilConstF32(e->m, 1.0f)));
  return dxilCast(e->m, DX_TY_I32, DX_CAST_FPTOSI, dxCallUnaryF32(e, DXOP_ROUND_NE, dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_MUL, cl, dxilConstF32(e->m, scale), 0u)));
}
static DxVal dxUnpackUnorm(DxEmit *e, DxVal u, float inv_scale) {
  DxVal x = dxilCast(e->m, DX_TY_FLOAT, DX_CAST_UITOFP, u);
  DxVal r = dxilConstF32(e->m, inv_scale);
  DxVal q = dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_MUL, x, r, 0u);
  DxVal neg_d = dxilConstF32(e->m, inv_scale == 1.0f / 255.0f ? -255.0f : -65535.0f);
  DxVal err = dxCallTerF32(e, DXOP_FMA, q, neg_d, x);
  return dxFromF32(e, dxCallTerF32(e, DXOP_FMA, err, r, q));
}
static DxVal dxUnpackSnorm(DxEmit *e, DxVal s, float inv_scale) {
  DxVal f = dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_MUL, dxilCast(e->m, DX_TY_FLOAT, DX_CAST_SITOFP, s), dxilConstF32(e->m, inv_scale), 0u);
  return dxFromF32(e, dxCallBinF32(e, DXOP_FMAX, f, dxilConstF32(e->m, -1.0f)));
}
static DxVal dxSext16(DxEmit *e, DxVal u) {
  DxVal c16 = dxilConstI32(e->m, 16u);
  return dxilBinop(e->m, DX_TY_I32, DX_BIN_ASHR, dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, u, c16, 0u), c16, 0u);
}
static DxVal dxSext8(DxEmit *e, DxVal u) {
  DxVal c24 = dxilConstI32(e->m, 24u);
  return dxilBinop(e->m, DX_TY_I32, DX_BIN_ASHR, dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, u, c24, 0u), c24, 0u);
}

// R86-24a T1-1: the packed 32-bit buffer formats (10_11_11, 11_11_10, 10_10_10_2, 2_10_10_10) and SCALED numbers,
// decoded exactly as src/gpuc/compile/formats.metal (g_split, g_decode1, g_small; tests/unit/test_typed_fmt_dxil.c).
// formats.metal g_ratio: x / d rounded once (the refinement dxUnpackUnorm uses for 8 and 16 bits).
static DxVal dxRatioF32(DxEmit *e, DxVal x, float d) {
  DxVal r = dxilConstF32(e->m, 1.0f / d);
  DxVal q = dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_MUL, x, r, 0u);
  DxVal err = dxCallTerF32(e, DXOP_FMA, q, dxilConstF32(e->m, -d), x);
  return dxCallTerF32(e, DXOP_FMA, err, r, q);
}
// g_small: an unsigned float of 10 or 11 bits (5-bit exponent, no sign) -> f32 bits.
static DxVal dxSmallFloat(DxEmit *e, DxVal v, unsigned bits) {
  unsigned m = bits - 5u;
  DxVal ex = dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, v, dxilConstI32(e->m, m), 0u);
  DxVal f = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, v, dxilConstI32(e->m, (1u << m) - 1u), 0u);
  DxVal fm = dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, f, dxilConstI32(e->m, 23u - m), 0u);
  DxVal inf = dxilBinop(e->m, DX_TY_I32, DX_BIN_OR, fm, dxilConstI32(e->m, 0x7f800000u), 0u);
  DxVal nrm = dxilBinop(e->m, DX_TY_I32, DX_BIN_OR,
                        dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, ex, dxilConstI32(e->m, 112u), 0u),
                                  dxilConstI32(e->m, 23u), 0u), fm, 0u);
  float scale;
  uint32_t sbits = (127u - 14u - m) << 23;
  memcpy(&scale, &sbits, 4);
  DxVal den = dxFromF32(e, dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_MUL, dxilCast(e->m, DX_TY_FLOAT, DX_CAST_UITOFP, f),
                                     dxilConstF32(e->m, scale), 0u));
  return dxilSelect(e->m, DX_TY_I32, dxilCmp(e->m, DX_ICMP_EQ, ex, dxilConstI32(e->m, 31u)), inf,
                    dxilSelect(e->m, DX_TY_I32, dxilCmp(e->m, DX_ICMP_NE, ex, dxilConstI32(e->m, 0u)), nrm, den));
}
// One component of a packed format: bits [off, off + bits) of the dword w, by number (DXF_*), as g_decode1.
static DxVal dxDecodeField(DxEmit *e, DxVal w, unsigned off, unsigned bits, unsigned num) {
  DxVal v = off ? dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, w, dxilConstI32(e->m, off), 0u) : w;
  if (off + bits < 32u) v = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, v, dxilConstI32(e->m, (1u << bits) - 1u), 0u);
  DxVal s = DX_VAL_NONE;
  if (num == DXF_SNORM || num == DXF_SSCALED || num == DXF_SINT) {
    DxVal hi = (off + bits < 32u) ? dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, w, dxilConstI32(e->m, 32u - off - bits), 0u) : w;
    s = dxilBinop(e->m, DX_TY_I32, DX_BIN_ASHR, hi, dxilConstI32(e->m, 32u - bits), 0u);
  }
  float top = (float)((1u << bits) - 1u);
  switch (num) {
    case DXF_UNORM:   return dxFromF32(e, dxRatioF32(e, dxilCast(e->m, DX_TY_FLOAT, DX_CAST_UITOFP, v), top));
    case DXF_SNORM:   return dxFromF32(e, dxCallBinF32(e, DXOP_FMAX, dxRatioF32(e, dxilCast(e->m, DX_TY_FLOAT, DX_CAST_SITOFP, s),
                                                                               (float)(((1u << bits) - 1u) >> 1)),
                                                       dxilConstF32(e->m, -1.0f)));
    case DXF_USCALED: return dxFromF32(e, dxilCast(e->m, DX_TY_FLOAT, DX_CAST_UITOFP, v));
    case DXF_SSCALED: return dxFromF32(e, dxilCast(e->m, DX_TY_FLOAT, DX_CAST_SITOFP, s));
    case DXF_UINT:    return v;
    case DXF_SINT:    return s;
    default:          return dxSmallFloat(e, v, bits);
  }
}
// USCALED / SSCALED of a non-packed layout: the UINT / SINT twin's components, converted to float.
static void dxScaleParts(DxEmit *e, unsigned num, unsigned n, DxVal parts[4]) {
  if (num != DXF_USCALED && num != DXF_SSCALED) return;
  for (unsigned k = 0; k < n && k < 4u; k++)
    parts[k] = dxFromF32(e, dxilCast(e->m, DX_TY_FLOAT, num == DXF_SSCALED ? DX_CAST_SITOFP : DX_CAST_UITOFP, parts[k]));
}

// Map AMD V# format code (w[3]>>12 & 0x7f) -> msc typed raw mode (matches exec_metal.m msc_map_typed_raw_mode)
static DxVal dxFmtToMode(DxEmit *e, DxVal fmt) {
  static const struct { uint32_t fmt, mode; } kMap[] = {
    {11u, 1u}, {12u, 20u}, {13u, 11u}, {18u, 2u}, {5u, 3u},
    {1u, 22u}, {2u, 23u}, {6u, 24u}, {7u, 25u}, {8u, 26u},
    {14u, 27u}, {15u, 28u}, {19u, 29u}, {61u, 30u},
    {62u, 4u}, {63u, 4u}, {64u, 4u}, {75u, 5u}, {76u, 5u}, {77u, 5u},
    {27u, 6u}, {28u, 21u}, {29u, 10u}, {23u, 12u}, {24u, 13u},
    {60u, 7u}, {56u, 14u}, {57u, 15u},
    {69u, 8u}, {70u, 18u}, {71u, 9u}, {65u, 16u}, {66u, 17u},
    {72u, 19u}, {73u, 19u}, {74u, 19u},
  };
  DxVal res = dxilConstI32(e->m, 0u); // default R32 (20,21,22)
  for (size_t i = 0; i < sizeof(kMap) / sizeof(kMap[0]); i++) {
    res = dxilSelect(e->m, DX_TY_I32, dxilCmp(e->m, DX_ICMP_EQ, fmt, dxilConstI32(e->m, kMap[i].fmt)),
                     dxilConstI32(e->m, kMap[i].mode), res);
  }
  return res;
}

// E_MTBUF compile-time formats: dxFmtDescribe / dxFmtLegacyMode (dxil_fmt.h). R86-24a T1-1: the former constant
// lookup here returned mode 0 (one raw dword, y..w = 0) for every format it did not list (2_10_10_10 mesh tangents).

static unsigned dxTypedModeEb(unsigned mode) {
  uint32_t bit = (mode < 31u) ? (1u << mode) : 0u;
  if (bit & 0x01C00008u) return 1u;
  if (bit & 0x3E100806u) return 2u;
  if (bit & 0x4020F4C1u) return 4u;
  if (bit & 0x00070310u) return 8u;
  if (mode == 19u) return 12u;
  if (mode == 5u)  return 16u;
  return 4u;
}

static unsigned dxTypedLoadNdw(unsigned mode, unsigned cnt) {
  unsigned eb = dxTypedModeEb(mode);
  if (eb <= 4u) return 1u;
  if (mode == 4u)  return (cnt >= 2u) ? 2u : 1u;
  if (eb == 8u)    return (cnt >= 3u) ? 2u : 1u; // RGBA16: ch0..1 in w0, ch2..3 in w1
  if (mode == 19u) return (cnt >= 3u) ? 3u : cnt;
  if (mode == 5u)  return (cnt >= 4u) ? 4u : cnt;
  return 1u;
}

static DxVal dxUnpackByteCh(DxEmit *e, unsigned mode, DxVal b) {
  if (mode == 22u || mode == 27u || mode == 14u) return dxUnpackUnorm(e, b, 1.0f / 255.0f);
  if (mode == 23u || mode == 28u || mode == 15u) return dxUnpackSnorm(e, dxSext8(e, b), 1.0f / 127.0f);
  if (mode == 24u || mode == 29u || mode == 30u) return dxSext8(e, b);
  return b;
}

static DxVal dxUnpackHalfCh(DxEmit *e, unsigned mode, DxVal h) {
  if (mode == 11u || mode == 10u || mode == 9u)  return dxFromF32(e, dxF16ToF32(e, h));
  if (mode == 25u || mode == 12u || mode == 16u) return dxUnpackUnorm(e, h, 1.0f / 65535.0f);
  if (mode == 26u || mode == 13u || mode == 17u) return dxUnpackSnorm(e, dxSext16(e, h), 1.0f / 32767.0f);
  if (mode == 20u || mode == 21u || mode == 18u) return dxSext16(e, h);
  return h;
}

// Single-mode exact unpack matching dxUnpackTypedRaw bit-for-bit across all 31 modes (0..30)
static void dxUnpackTypedSpec(DxEmit *e, unsigned mode, unsigned cnt, DxVal sub_idx,
                              const DxVal w[4], DxVal parts[4]) {
  DxVal c0 = dxilConstI32(e->m, 0u);
  DxVal mff = dxilConstI32(e->m, 0xffu), mffff = dxilConstI32(e->m, 0xffffu);
  parts[0] = parts[1] = parts[2] = parts[3] = c0;
  uint32_t bit = (mode < 31u) ? (1u << mode) : 0u;
  if (mode == 0u || mode == 4u || mode == 19u || mode == 5u) {
    unsigned nch = (mode == 0u) ? 1u : (mode == 4u) ? 2u : (mode == 19u) ? 3u : 4u;
    for (unsigned k = 0; k < cnt && k < nch; k++) parts[k] = w[k];
    return;
  }
  if (bit & 0x01C00008u) { // R8 (eb=1)
    DxVal sh8 = dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, sub_idx, dxilConstI32(e->m, 3u), 0u), dxilConstI32(e->m, 3u), 0u);
    DxVal v8  = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, w[0], sh8, 0u), mff, 0u);
    parts[0] = dxUnpackByteCh(e, mode, v8);
    return;
  }
  if (bit & 0x3E100806u) { // R16 or RG8 (eb=2)
    DxVal sh16 = dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, sub_idx, dxilConstI32(e->m, 1u), 0u), dxilConstI32(e->m, 4u), 0u);
    DxVal p16  = dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, w[0], sh16, 0u);
    if (bit & 0x38000004u) { // RG8 (2 ch)
      parts[0] = dxUnpackByteCh(e, mode, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, p16, mff, 0u));
      if (cnt >= 2u) {
        DxVal b1 = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, p16, dxilConstI32(e->m, 8u), 0u), mff, 0u);
        parts[1] = dxUnpackByteCh(e, mode, b1);
      }
    } else { // R16 (1 ch)
      parts[0] = dxUnpackHalfCh(e, mode, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, p16, mffff, 0u));
    }
    return;
  }
  if (bit & 0x4000C080u) { // RGBA8 (eb=4, 4 ch)
    for (unsigned k = 0; k < cnt && k < 4u; k++) {
      DxVal shifted = k ? dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, w[0], dxilConstI32(e->m, k * 8u), 0u) : w[0];
      DxVal b = (k < 3u) ? dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, shifted, mff, 0u) : shifted;
      parts[k] = dxUnpackByteCh(e, mode, b);
    }
    return;
  }
  // RG16 (eb=4, 2 ch) or RGBA16 (eb=8, 4 ch)
  unsigned nch = (bit & 0x00070300u) ? 4u : 2u;
  for (unsigned k = 0; k < cnt && k < nch; k++) {
    DxVal src = (k < 2u) ? w[0] : w[1];
    DxVal h = (k & 1u) ? dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, src, dxilConstI32(e->m, 16u), 0u)
                       : dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, src, mffff, 0u);
    parts[k] = dxUnpackHalfCh(e, mode, h);
  }
}

static DxVal dxPackByteCh(DxEmit *e, unsigned mode, DxVal v) {
  DxVal mff = dxilConstI32(e->m, 0xffu);
  if (mode == 22u || mode == 27u || mode == 14u) return dxPackUnorm(e, v, 255.0f);
  if (mode == 23u || mode == 28u || mode == 15u) return dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxPackSnorm(e, v, 127.0f), mff, 0u);
  if (mode == 24u || mode == 29u || mode == 30u) {
    DxVal cl = dxCallBinI32(e, DXOP_IMIN, dxCallBinI32(e, DXOP_IMAX, v, dxilConstI32(e->m, (uint32_t)-128)), dxilConstI32(e->m, 127u));
    return dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, cl, mff, 0u);
  }
  return dxCallBinI32(e, DXOP_UMIN, v, mff);
}

static DxVal dxPackHalfCh(DxEmit *e, unsigned mode, DxVal v) {
  DxVal mffff = dxilConstI32(e->m, 0xffffu);
  if (mode == 11u || mode == 10u || mode == 9u)  return dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxF32ToF16(e, dxAsF32(e, v)), mffff, 0u);
  if (mode == 25u || mode == 12u || mode == 16u) return dxPackUnorm(e, v, 65535.0f);
  if (mode == 26u || mode == 13u || mode == 17u) return dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxPackSnorm(e, v, 32767.0f), mffff, 0u);
  if (mode == 20u || mode == 21u || mode == 18u) {
    DxVal cl = dxCallBinI32(e, DXOP_IMIN, dxCallBinI32(e, DXOP_IMAX, v, dxilConstI32(e->m, (uint32_t)-32768)), dxilConstI32(e->m, 32767u));
    return dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, cl, mffff, 0u);
  }
  return dxCallBinI32(e, DXOP_UMIN, v, mffff);
}

// Single-mode exact store matching dxEmitTypedStoreCommon bit-for-bit across all 31 modes (0..30)
static void dxEmitTypedStoreSpec(DxEmit *e, DxVal gh, const DxBufInfo *bi, DxVal gboff,
                                 unsigned mode, DxVal vidx, const DxVal v[4]) {
  DxVal u = dxilConstUndef(e->m, DX_TY_I32);
  uint32_t bit = (mode < 31u) ? (1u << mode) : 0u;
  if (mode == 0u || mode == 4u || mode == 19u || mode == 5u) {
    DxVal off;
    uint8_t mask;
    if (mode == 0u) {
      off = bi ? dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, gboff, dxilConstI32(e->m, ~3u), 0u) : dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, vidx, dxilConstI32(e->m, 2u), 0u);
      mask = 1u;
    } else if (mode == 4u) {
      off = bi ? dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, gboff, dxilConstI32(e->m, ~3u), 0u) : dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, vidx, dxilConstI32(e->m, 3u), 0u);
      mask = 3u;
    } else if (mode == 19u) {
      off = bi ? dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, gboff, dxilConstI32(e->m, ~3u), 0u) : dxilBinop(e->m, DX_TY_I32, DX_BIN_MUL, vidx, dxilConstI32(e->m, 12u), 0u);
      mask = 7u;
    } else {
      off = bi ? dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, gboff, dxilConstI32(e->m, ~3u), 0u) : dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, vidx, dxilConstI32(e->m, 4u), 0u);
      mask = 15u;
    }
    DxVal sa[10] = {
      dxilConstI32(e->m, DXOP_RAW_BUF_STORE), gh, off, u,
      v[0], (mask & 2u) ? v[1] : u, (mask & 4u) ? v[2] : u, (mask & 8u) ? v[3] : u,
      dxilConstI8(e->m, mask), dxilConstI32(e->m, 4u)
    };
    dxilCall(e->m, DX_FN_RAW_BUF_STORE_I32, sa, 10u);
    return;
  }
  if (bit & 0x01C00008u) { // eb=1 R8
    DxVal p8 = dxPackByteCh(e, mode, v[0]);
    dxRawSubStoreInBlock(e, gh, bi ? gboff : vidx, p8, 0);
    return;
  }
  if (bit & 0x3E100806u) { // eb=2 R16 or RG8
    DxVal val16;
    if (bit & 0x38000004u) { // RG8
      DxVal b0 = dxPackByteCh(e, mode, v[0]);
      DxVal b1 = dxPackByteCh(e, mode, v[1]);
      val16 = dxilBinop(e->m, DX_TY_I32, DX_BIN_OR, b0, dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, b1, dxilConstI32(e->m, 8u), 0u), 0u);
    } else { // R16
      val16 = dxPackHalfCh(e, mode, v[0]);
    }
    dxRawSubStoreInBlock(e, gh, bi ? gboff : dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, vidx, dxilConstI32(e->m, 1u), 0u), val16, 1);
    return;
  }
  if (bit & 0x4020F4C0u) { // eb=4 packed (RG16 or RGBA8)
    DxVal pk4;
    if (bit & 0x4000C080u) { // RGBA8
      DxVal b0 = dxPackByteCh(e, mode, v[0]), b1 = dxPackByteCh(e, mode, v[1]);
      DxVal b2 = dxPackByteCh(e, mode, v[2]), b3 = dxPackByteCh(e, mode, v[3]);
      pk4 = dxilBinop(e->m, DX_TY_I32, DX_BIN_OR,
                      dxilBinop(e->m, DX_TY_I32, DX_BIN_OR, b0, dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, b1, dxilConstI32(e->m, 8u), 0u), 0u),
                      dxilBinop(e->m, DX_TY_I32, DX_BIN_OR, dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, b2, dxilConstI32(e->m, 16u), 0u),
                                dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, b3, dxilConstI32(e->m, 24u), 0u), 0u), 0u);
    } else { // RG16
      DxVal h0 = dxPackHalfCh(e, mode, v[0]), h1 = dxPackHalfCh(e, mode, v[1]);
      pk4 = dxilBinop(e->m, DX_TY_I32, DX_BIN_OR, h0, dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, h1, dxilConstI32(e->m, 16u), 0u), 0u);
    }
    DxVal o4 = bi ? dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, gboff, dxilConstI32(e->m, ~3u), 0u) : dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, vidx, dxilConstI32(e->m, 2u), 0u);
    DxVal sa4[10] = { dxilConstI32(e->m, DXOP_RAW_BUF_STORE), gh, o4, u, pk4, u, u, u, dxilConstI8(e->m, 1u), dxilConstI32(e->m, 4u) };
    dxilCall(e->m, DX_FN_RAW_BUF_STORE_I32, sa4, 10u);
    return;
  }
  // eb=8 packed (RGBA16)
  DxVal h0 = dxPackHalfCh(e, mode, v[0]), h1 = dxPackHalfCh(e, mode, v[1]);
  DxVal h2 = dxPackHalfCh(e, mode, v[2]), h3 = dxPackHalfCh(e, mode, v[3]);
  DxVal pk0 = dxilBinop(e->m, DX_TY_I32, DX_BIN_OR, h0, dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, h1, dxilConstI32(e->m, 16u), 0u), 0u);
  DxVal pk1 = dxilBinop(e->m, DX_TY_I32, DX_BIN_OR, h2, dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, h3, dxilConstI32(e->m, 16u), 0u), 0u);
  DxVal o8 = bi ? dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, gboff, dxilConstI32(e->m, ~3u), 0u) : dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, vidx, dxilConstI32(e->m, 3u), 0u);
  DxVal sa8[10] = { dxilConstI32(e->m, DXOP_RAW_BUF_STORE), gh, o8, u, pk0, pk1, u, u, dxilConstI8(e->m, 3u), dxilConstI32(e->m, 4u) };
  dxilCall(e->m, DX_FN_RAW_BUF_STORE_I32, sa8, 10u);
}

// Mode bitmasks covering all 31 typed raw buffer modes (0..30) by element byte size & family:
//   eb=1  (R8: 3,22,23,24)                         = 0x01C00008u
//   eb=2  (R16: 1,11,20,25,26 | RG8: 2,27,28,29)   = 0x3E100806u (RG8 = 0x38000004u)
//   eb=4  (R32: 0 | RG16: 6,10,12,13,21 | RGBA8: 7,14,15,30) = 0x4020F4C1u (packed = 0x4020F4C0u, RGBA8 = 0x4000C080u)
//   eb=8  (RG32: 4 | RGBA16: 8,9,16,17,18)         = 0x00070310u (RGBA16 = 0x00070300u)
//   eb=12 (RGB32: 19)                              = 0x00080000u
//   eb=16 (RGBA32: 5)                              = 0x00000020u
static DxVal dxModeInMask(DxEmit *e, DxVal mode, uint32_t mask) {
  DxVal bit = dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, dxilConstI32(e->m, 1u), mode, 0u);
  return dxilCmp(e->m, DX_ICMP_NE, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, bit, dxilConstI32(e->m, mask), 0u), dxilConstI32(e->m, 0u));
}

static void dxUnpackTypedAll(DxEmit *e, DxVal mode, unsigned cnt, DxVal sub_idx,
                             DxVal w0, DxVal w1, DxVal w2, DxVal w3, DxVal parts[4]) {
  DxVal c0 = dxilConstI32(e->m, 0u), c1 = dxilConstI32(e->m, 1u), c3 = dxilConstI32(e->m, 3u);
  DxVal mff = dxilConstI32(e->m, 0xffu), mffff = dxilConstI32(e->m, 0xffffu);
  parts[0] = parts[1] = parts[2] = parts[3] = c0;

  // 1-channel R8 (eb=1: 3,22,23,24)
  DxVal sh8 = dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, sub_idx, c3, 0u), c3, 0u);
  DxVal v8  = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, w0, sh8, 0u), mff, 0u);
  DxVal s8  = dxSext8(e, v8);
  DxVal r8  = dxilSelect(e->m, DX_TY_I32, dxilCmp(e->m, DX_ICMP_EQ, mode, dxilConstI32(e->m, 22u)), dxUnpackUnorm(e, v8, 1.0f / 255.0f),
              dxilSelect(e->m, DX_TY_I32, dxilCmp(e->m, DX_ICMP_EQ, mode, dxilConstI32(e->m, 23u)), dxUnpackSnorm(e, s8, 1.0f / 127.0f),
              dxilSelect(e->m, DX_TY_I32, dxilCmp(e->m, DX_ICMP_EQ, mode, dxilConstI32(e->m, 24u)), s8, v8)));

  // 1-channel R16 (eb=2: 1,11,20,25,26)
  DxVal sh16 = dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, sub_idx, c1, 0u), dxilConstI32(e->m, 4u), 0u);
  DxVal p16  = dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, w0, sh16, 0u);
  DxVal v16  = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, p16, mffff, 0u);
  DxVal s16  = dxSext16(e, v16);
  DxVal r16  = dxilSelect(e->m, DX_TY_I32, dxilCmp(e->m, DX_ICMP_EQ, mode, dxilConstI32(e->m, 11u)), dxFromF32(e, dxF16ToF32(e, v16)),
               dxilSelect(e->m, DX_TY_I32, dxilCmp(e->m, DX_ICMP_EQ, mode, dxilConstI32(e->m, 20u)), s16,
               dxilSelect(e->m, DX_TY_I32, dxilCmp(e->m, DX_ICMP_EQ, mode, dxilConstI32(e->m, 25u)), dxUnpackUnorm(e, v16, 1.0f / 65535.0f),
               dxilSelect(e->m, DX_TY_I32, dxilCmp(e->m, DX_ICMP_EQ, mode, dxilConstI32(e->m, 26u)), dxUnpackSnorm(e, s16, 1.0f / 32767.0f), v16))));

  // 2-channel RG8 (eb=2: 2,27,28,29)
  DxVal rg8_u[2] = { dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, p16, mff, 0u),
                     dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, p16, dxilConstI32(e->m, 8u), 0u), mff, 0u) };
  DxVal rg8[2];
  for (unsigned k = 0; k < 2u; k++) {
    DxVal sk = dxSext8(e, rg8_u[k]);
    rg8[k] = dxilSelect(e->m, DX_TY_I32, dxilCmp(e->m, DX_ICMP_EQ, mode, dxilConstI32(e->m, 27u)), dxUnpackUnorm(e, rg8_u[k], 1.0f / 255.0f),
             dxilSelect(e->m, DX_TY_I32, dxilCmp(e->m, DX_ICMP_EQ, mode, dxilConstI32(e->m, 28u)), dxUnpackSnorm(e, sk, 1.0f / 127.0f),
             dxilSelect(e->m, DX_TY_I32, dxilCmp(e->m, DX_ICMP_EQ, mode, dxilConstI32(e->m, 29u)), sk, rg8_u[k])));
  }

  // 2-channel RG16 (eb=4: 6,10,12,13,21) & 4-channel RGBA16 (eb=8: 8,9,16,17,18) share 16-bit lane unpack
  DxVal h16[4] = {
    dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, w0, mffff, 0u),
    dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, w0, dxilConstI32(e->m, 16u), 0u),
    dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, w1, mffff, 0u),
    dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, w1, dxilConstI32(e->m, 16u), 0u),
  };
  DxVal is_h_f16 = dxModeInMask(e, mode, (1u << 9) | (1u << 10));
  DxVal is_h_un  = dxModeInMask(e, mode, (1u << 12) | (1u << 16));
  DxVal is_h_sn  = dxModeInMask(e, mode, (1u << 13) | (1u << 17));
  DxVal is_h_si  = dxModeInMask(e, mode, (1u << 18) | (1u << 21));
  DxVal hv[4];
  for (unsigned k = 0; k < 4u; k++) {
    DxVal sh = dxSext16(e, h16[k]);
    hv[k] = dxilSelect(e->m, DX_TY_I32, is_h_f16, dxFromF32(e, dxF16ToF32(e, h16[k])),
            dxilSelect(e->m, DX_TY_I32, is_h_un,  dxUnpackUnorm(e, h16[k], 1.0f / 65535.0f),
            dxilSelect(e->m, DX_TY_I32, is_h_sn,  dxUnpackSnorm(e, sh, 1.0f / 32767.0f),
            dxilSelect(e->m, DX_TY_I32, is_h_si,  sh, h16[k]))));
  }

  // 4-channel RGBA8 (eb=4: 7,14,15,30)
  DxVal b8[4] = {
    dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, w0, mff, 0u),
    dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, w0, dxilConstI32(e->m, 8u), 0u), mff, 0u),
    dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, w0, dxilConstI32(e->m, 16u), 0u), mff, 0u),
    dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, w0, dxilConstI32(e->m, 24u), 0u),
  };
  DxVal is_b_un = dxilCmp(e->m, DX_ICMP_EQ, mode, dxilConstI32(e->m, 14u));
  DxVal is_b_sn = dxilCmp(e->m, DX_ICMP_EQ, mode, dxilConstI32(e->m, 15u));
  DxVal is_b_si = dxilCmp(e->m, DX_ICMP_EQ, mode, dxilConstI32(e->m, 30u));
  DxVal bv[4];
  for (unsigned k = 0; k < 4u; k++) {
    DxVal sb = dxSext8(e, b8[k]);
    bv[k] = dxilSelect(e->m, DX_TY_I32, is_b_un, dxUnpackUnorm(e, b8[k], 1.0f / 255.0f),
            dxilSelect(e->m, DX_TY_I32, is_b_sn, dxUnpackSnorm(e, sb, 1.0f / 127.0f),
            dxilSelect(e->m, DX_TY_I32, is_b_si, sb, b8[k])));
  }

  DxVal is_raw32 = dxModeInMask(e, mode, (1u << 0) | (1u << 4) | (1u << 5) | (1u << 19));
  DxVal is_r8    = dxModeInMask(e, mode, 0x01C00008u);
  DxVal is_r16   = dxModeInMask(e, mode, 0x06100802u);
  DxVal is_rg8   = dxModeInMask(e, mode, 0x38000004u);
  DxVal is_rgba8 = dxModeInMask(e, mode, 0x4000C080u);
  DxVal has_ch1  = dxModeInMask(e, mode, ~0x07D0080Bu); // not R32/R16/R8
  DxVal has_ch2  = dxModeInMask(e, mode, (1u << 5) | (1u << 19) | 0x4000C080u | 0x00070300u); // 3 or 4 ch
  DxVal has_ch3  = dxModeInMask(e, mode, (1u << 5) | 0x4000C080u | 0x00070300u); // 4 ch

  DxVal ch[4];
  ch[0] = dxilSelect(e->m, DX_TY_I32, is_raw32, w0,
          dxilSelect(e->m, DX_TY_I32, is_r8, r8,
          dxilSelect(e->m, DX_TY_I32, is_r16, r16,
          dxilSelect(e->m, DX_TY_I32, is_rg8, rg8[0],
          dxilSelect(e->m, DX_TY_I32, is_rgba8, bv[0], hv[0])))));
  ch[1] = dxilSelect(e->m, DX_TY_I32, has_ch1,
          dxilSelect(e->m, DX_TY_I32, is_raw32, w1,
          dxilSelect(e->m, DX_TY_I32, is_rg8, rg8[1],
          dxilSelect(e->m, DX_TY_I32, is_rgba8, bv[1], hv[1]))), c0);
  ch[2] = dxilSelect(e->m, DX_TY_I32, has_ch2,
          dxilSelect(e->m, DX_TY_I32, is_raw32, w2,
          dxilSelect(e->m, DX_TY_I32, is_rgba8, bv[2], hv[2])), c0);
  ch[3] = dxilSelect(e->m, DX_TY_I32, has_ch3,
          dxilSelect(e->m, DX_TY_I32, is_raw32, w3,
          dxilSelect(e->m, DX_TY_I32, is_rgba8, bv[3], hv[3])), c0);
  for (unsigned k = 0; k < cnt && k < 4u; k++) parts[k] = ch[k];
}

// One way through a chain of branches by run-time format: each arm leaves its values here, the join block takes them.
typedef struct { uint32_t join, n, from[12]; DxVal v[12][4]; } DxArms;
static void dxArmsOpen(DxEmit *e, DxArms *a) { a->join = dxilAddBlock(e->m); a->n = 0u; }
static void dxArmEnd(DxEmit *e, DxArms *a, const DxVal v[4]) {
  a->from[a->n] = dxilCurBlock(e->m);
  memcpy(a->v[a->n++], v, sizeof a->v[0]);
  dxilBr(e->m, a->join);
}
// Starts the arm for `cond`; returns the block to go on in when it does not hold.
static uint32_t dxArmIf(DxEmit *e, DxVal cond) {
  uint32_t yes = dxilAddBlock(e->m), no = dxilAddBlock(e->m);
  dxilCondBr(e->m, cond, yes, no);
  dxilSetBlock(e->m, yes);
  return no;
}
static void dxArmsJoin(DxEmit *e, DxArms *a, unsigned cnt, DxVal out[4]) {
  dxilSetBlock(e->m, a->join);
  for (unsigned k = 0; k < cnt; k++) {
    out[k] = dxilPhi(e->m, DX_TY_I32);
    for (uint32_t i = 0; i < a->n; i++) dxilPhiAdd(e->m, out[k], a->v[i][k], a->from[i]);
  }
}
// dxUnpackTypedAll's result. With LEAN_FORMAT only the code of the format at hand runs: the frequent ones have an arm of their own
// (dxUnpackTypedSpec, the same arithmetic), the rest takes the general code. The format belongs to the whole draw or dispatch as a rule, so lanes agree.
// It ends in a new block: the caller sets blk_exit.
static void dxUnpackTypedRaw(DxEmit *e, DxVal mode, unsigned cnt, DxVal sub_idx,
                             DxVal w0, DxVal w1, DxVal w2, DxVal w3, DxVal parts[4]) {
  if (!(dxLean() & LEAN_FORMAT)) { dxUnpackTypedAll(e, mode, cnt, sub_idx, w0, w1, w2, w3, parts); return; }
  static const uint8_t kOwn[] = { 14, 9, 17, 16, 10, 13, 15 };   // RGBA8 unorm, RGBA16 float, snorm, unorm, RG16 float, snorm, RGBA8 snorm
  DxVal c0 = dxilConstI32(e->m, 0u), w[4] = { w0, w1, w2, w3 }, v[4];
  DxArms a;
  parts[0] = parts[1] = parts[2] = parts[3] = c0;
  dxArmsOpen(e, &a);
  uint32_t no = dxArmIf(e, dxModeInMask(e, mode, (1u << 0) | (1u << 4) | (1u << 5) | (1u << 19)));
  v[0] = w0;
  v[1] = dxilSelect(e->m, DX_TY_I32, dxilCmp(e->m, DX_ICMP_EQ, mode, c0), c0, w1);
  v[2] = dxilSelect(e->m, DX_TY_I32, dxModeInMask(e, mode, (1u << 5) | (1u << 19)), w2, c0);
  v[3] = dxilSelect(e->m, DX_TY_I32, dxilCmp(e->m, DX_ICMP_EQ, mode, dxilConstI32(e->m, 5u)), w3, c0);
  dxArmEnd(e, &a, v);
  dxilSetBlock(e->m, no);
  for (unsigned i = 0; i < sizeof kOwn; i++) {
    no = dxArmIf(e, dxilCmp(e->m, DX_ICMP_EQ, mode, dxilConstI32(e->m, kOwn[i])));
    dxUnpackTypedSpec(e, kOwn[i], cnt, sub_idx, w, v);
    dxArmEnd(e, &a, v);
    dxilSetBlock(e->m, no);
  }
  dxUnpackTypedAll(e, mode, cnt, sub_idx, w0, w1, w2, w3, v);
  dxArmEnd(e, &a, v);
  dxArmsJoin(e, &a, cnt < 4u ? cnt : 4u, parts);
}

// ---- R86-24a T1-1: dynamic V# buffer_load_format_* / buffer_store_format_* (the format and DST_SEL are V# fields) ----
// The legacy modes above cover the formats msc_map_typed_raw_mode knows. A V# may name any GFX10 format and selector,
// so these sites now decode exactly as formats.metal g_fetch / g_put: SCALED, the packed 32-bit layouts, no element,
// a missing w (1 / 1.0f), DST_SEL (0, 1, X..W) and its inverse on stores.
enum { DXFS_LEGACY, DXFS_SCALED, DXFS_SSCALED, DXFS_PACKED, DXFS_INT, DXFS_FOUR };
static void dxFmtSetMask(unsigned kind, uint32_t m[4]) {
  m[0] = m[1] = m[2] = m[3] = 0u;
  for (uint32_t f = 0; f < 128u; f++) {
    DxFmtDesc d;
    if (!dxFmtDescribe(f, &d) || d.layout == DXF_L_NONE) continue;
    int scaled = d.num == DXF_USCALED || d.num == DXF_SSCALED, in = 0;
    switch (kind) {
      case DXFS_LEGACY:  in = d.legacy_mode >= 0 && !scaled; break;
      case DXFS_SCALED:  in = d.legacy_mode >= 0 && scaled; break;
      case DXFS_SSCALED: in = d.legacy_mode >= 0 && d.num == DXF_SSCALED; break;
      case DXFS_PACKED:  in = d.legacy_mode < 0; break;
      case DXFS_INT:     in = d.num == DXF_UINT || d.num == DXF_SINT; break;
      default:           in = d.nch == 4u; break;
    }
    if (in) m[f >> 5] |= 1u << (f & 31u);
  }
}
// fmt (0..127) is in the set `kind`.
static DxVal dxFmtIn(DxEmit *e, DxVal fmt, unsigned kind) {
  uint32_t m[4];
  dxFmtSetMask(kind, m);
  DxVal hi = dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, fmt, dxilConstI32(e->m, 5u), 0u);
  DxVal word = dxilSelect(e->m, DX_TY_I32, dxilCmp(e->m, DX_ICMP_EQ, hi, dxilConstI32(e->m, 0u)), dxilConstI32(e->m, m[0]),
               dxilSelect(e->m, DX_TY_I32, dxilCmp(e->m, DX_ICMP_EQ, hi, dxilConstI32(e->m, 1u)), dxilConstI32(e->m, m[1]),
               dxilSelect(e->m, DX_TY_I32, dxilCmp(e->m, DX_ICMP_EQ, hi, dxilConstI32(e->m, 2u)), dxilConstI32(e->m, m[2]),
                          dxilConstI32(e->m, m[3]))));
  DxVal bit = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND,
                        dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, word, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, fmt, dxilConstI32(e->m, 31u), 0u), 0u),
                        dxilConstI32(e->m, 1u), 0u);
  return dxilCmp(e->m, DX_ICMP_NE, bit, dxilConstI32(e->m, 0u));
}
static DxVal dxSelI32(DxEmit *e, DxVal c, DxVal a, DxVal b) { return dxilSelect(e->m, DX_TY_I32, c, a, b); }
static DxVal dxSelK(DxEmit *e, DxVal c, uint32_t a, DxVal b) { return dxilSelect(e->m, DX_TY_I32, c, dxilConstI32(e->m, a), b); }
static DxVal dxSelF(DxEmit *e, DxVal c, float a, float b) {
  return a == b ? dxilConstF32(e->m, a) : dxilSelect(e->m, DX_TY_FLOAT, c, dxilConstF32(e->m, a), dxilConstF32(e->m, b));
}
// The packed layout of a run-time format: 36 (10_11_11 FLOAT), 43 (11_11_10 FLOAT), 44..49 (10_10_10_2), else 50..55.
typedef struct { DxVal is6, is7, is8, num; } DxPackedSel;
static DxPackedSel dxPackedSel(DxEmit *e, DxVal fmt) {
  DxPackedSel p;
  p.is6 = dxilCmp(e->m, DX_ICMP_EQ, fmt, dxilConstI32(e->m, 36u));
  p.is7 = dxilCmp(e->m, DX_ICMP_EQ, fmt, dxilConstI32(e->m, 43u));
  DxVal r8 = dxilBinop(e->m, DX_TY_I32, DX_BIN_SUB, fmt, dxilConstI32(e->m, 44u), 0u);
  p.is8 = dxilCmp(e->m, DX_ICMP_ULT, r8, dxilConstI32(e->m, 6u));
  DxVal fl = dxilBinop(e->m, DX_TY_I1, DX_BIN_OR, p.is6, p.is7, 0u);
  p.num = dxSelK(e, fl, DXF_FLOAT, dxSelI32(e, p.is8, r8, dxilBinop(e->m, DX_TY_I32, DX_BIN_SUB, fmt, dxilConstI32(e->m, 50u), 0u)));
  return p;
}
// Component k's field of the run-time packed layout: a constant when the four layouts agree.
static DxVal dxPackedK(DxEmit *e, const DxPackedSel *p, unsigned k, int bits) {
  static const uint8_t kOff[4][4] = {{0, 11, 22, 0}, {0, 10, 21, 0}, {0, 2, 12, 22}, {0, 10, 20, 30}};
  static const uint8_t kBits[4][4] = {{11, 11, 10, 0}, {10, 11, 11, 0}, {2, 10, 10, 10}, {10, 10, 10, 2}};
  const uint8_t (*t)[4] = bits ? kBits : kOff;
  uint32_t a = t[0][k], b = t[1][k], c = t[2][k], d = t[3][k];
  if (k == 3u) a = b = c;   // 10_11_11 / 11_11_10 have no w (the missing-w default replaces it)
  if (a == b && b == c && c == d) return dxilConstI32(e->m, a);
  return dxSelK(e, p->is6, a, dxSelK(e, p->is7, b, dxSelK(e, p->is8, c, dxilConstI32(e->m, d))));
}
static DxVal dxRatioF32V(DxEmit *e, DxVal x, DxVal r, DxVal neg_d) {   // g_ratio with a run-time divisor
  DxVal q = dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_MUL, x, r, 0u);
  return dxCallTerF32(e, DXOP_FMA, dxCallTerF32(e, DXOP_FMA, q, neg_d, x), r, q);
}
// formats.metal g_decode1 of the four components of a run-time packed format (dword w).
static void dxDecodePackedDyn(DxEmit *e, const DxPackedSel *p, DxVal w, DxVal out[4]) {
  for (unsigned k = 0; k < 4u; k++) {
    DxVal off = dxPackedK(e, p, k, 0), bits = dxPackedK(e, p, k, 1);
    DxVal mask = dxilBinop(e->m, DX_TY_I32, DX_BIN_SUB, dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, dxilConstI32(e->m, 1u), bits, 0u),
                           dxilConstI32(e->m, 1u), 0u);
    DxVal v = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, w, off, 0u), mask, 0u);
    DxVal hi = dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, w,
                         dxilBinop(e->m, DX_TY_I32, DX_BIN_SUB, dxilConstI32(e->m, 32u), dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, off, bits, 0u), 0u), 0u);
    DxVal s = dxilBinop(e->m, DX_TY_I32, DX_BIN_ASHR, hi, dxilBinop(e->m, DX_TY_I32, DX_BIN_SUB, dxilConstI32(e->m, 32u), bits, 0u), 0u);
    DxVal b2 = dxilCmp(e->m, DX_ICMP_EQ, bits, dxilConstI32(e->m, 2u)), b10 = dxilCmp(e->m, DX_ICMP_EQ, bits, dxilConstI32(e->m, 10u));
    DxVal vf = dxilCast(e->m, DX_TY_FLOAT, DX_CAST_UITOFP, v), sf = dxilCast(e->m, DX_TY_FLOAT, DX_CAST_SITOFP, s);
    DxVal un = dxFromF32(e, dxRatioF32V(e, vf, dxilSelect(e->m, DX_TY_FLOAT, b2, dxilConstF32(e->m, 1.0f / 3.0f), dxSelF(e, b10, 1.0f / 1023.0f, 1.0f / 2047.0f)),
                                        dxilSelect(e->m, DX_TY_FLOAT, b2, dxilConstF32(e->m, -3.0f), dxSelF(e, b10, -1023.0f, -2047.0f))));
    DxVal sn = dxFromF32(e, dxCallBinF32(e, DXOP_FMAX,
                                         dxRatioF32V(e, sf, dxilSelect(e->m, DX_TY_FLOAT, b2, dxilConstF32(e->m, 1.0f), dxSelF(e, b10, 1.0f / 511.0f, 1.0f / 1023.0f)),
                                                     dxilSelect(e->m, DX_TY_FLOAT, b2, dxilConstF32(e->m, -1.0f), dxSelF(e, b10, -511.0f, -1023.0f))),
                                         dxilConstF32(e->m, -1.0f)));
    // g_small with m = bits - 5 (10_11_11 / 11_11_10 only)
    DxVal m6 = dxilCmp(e->m, DX_ICMP_EQ, bits, dxilConstI32(e->m, 11u));
    DxVal mm = dxSelK(e, m6, 6u, dxilConstI32(e->m, 5u));
    DxVal ex = dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, v, mm, 0u);
    DxVal fr = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, v, dxSelK(e, m6, 63u, dxilConstI32(e->m, 31u)), 0u);
    DxVal fm = dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, fr, dxSelK(e, m6, 17u, dxilConstI32(e->m, 18u)), 0u);
    DxVal nrm = dxilBinop(e->m, DX_TY_I32, DX_BIN_OR,
                          dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, ex, dxilConstI32(e->m, 112u), 0u), dxilConstI32(e->m, 23u), 0u), fm, 0u);
    float s6, s5;
    uint32_t b6 = (127u - 14u - 6u) << 23, b5 = (127u - 14u - 5u) << 23;
    memcpy(&s6, &b6, 4);
    memcpy(&s5, &b5, 4);
    DxVal den = dxFromF32(e, dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_MUL, dxilCast(e->m, DX_TY_FLOAT, DX_CAST_UITOFP, fr), dxSelF(e, m6, s6, s5), 0u));
    DxVal fl = dxSelI32(e, dxilCmp(e->m, DX_ICMP_EQ, ex, dxilConstI32(e->m, 31u)), dxilBinop(e->m, DX_TY_I32, DX_BIN_OR, fm, dxilConstI32(e->m, 0x7f800000u), 0u),
                        dxSelI32(e, dxilCmp(e->m, DX_ICMP_NE, ex, dxilConstI32(e->m, 0u)), nrm, den));
    DxVal n = p->num;
#define DXNUM(K) dxilCmp(e->m, DX_ICMP_EQ, n, dxilConstI32(e->m, K))
    out[k] = dxSelI32(e, DXNUM(DXF_UNORM), un, dxSelI32(e, DXNUM(DXF_SNORM), sn,
             dxSelI32(e, DXNUM(DXF_USCALED), dxFromF32(e, vf), dxSelI32(e, DXNUM(DXF_SSCALED), dxFromF32(e, sf),
             dxSelI32(e, DXNUM(DXF_UINT), v, dxSelI32(e, DXNUM(DXF_SINT), s, fl))))));
#undef DXNUM
  }
}
// DST_SEL component (formats.metal g_select): 0, 1 (1 or 1.0f), 4..7 = X..W; 2, 3 read 0.
static DxVal dxDstSel(DxEmit *e, DxVal s, const DxVal v[4], DxVal one) {
  DxVal pick = dxSelI32(e, dxilCmp(e->m, DX_ICMP_EQ, s, dxilConstI32(e->m, 4u)), v[0],
               dxSelI32(e, dxilCmp(e->m, DX_ICMP_EQ, s, dxilConstI32(e->m, 5u)), v[1],
               dxSelI32(e, dxilCmp(e->m, DX_ICMP_EQ, s, dxilConstI32(e->m, 6u)), v[2], v[3])));
  return dxSelI32(e, dxilCmp(e->m, DX_ICMP_UGE, s, dxilConstI32(e->m, 4u)), pick,
                  dxSelI32(e, dxilCmp(e->m, DX_ICMP_EQ, s, dxilConstI32(e->m, 1u)), one, dxilConstI32(e->m, 0u)));
}
static DxVal dxSelField(DxEmit *e, DxVal sel, unsigned k) {
  return dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, k ? dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, sel, dxilConstI32(e->m, 3u * k), 0u) : sel,
                   dxilConstI32(e->m, 7u), 0u);
}
// The 1- / 2-byte element's position in its aligned dword (as the legacy dynamic path).
static DxVal dxTypedSubIdx(DxEmit *e, DxVal mode, DxVal at64) {
  DxVal lo_b = dxilCast(e->m, DX_TY_I32, DX_CAST_TRUNC, at64);
  DxVal is_1b = dxilBinop(e->m, DX_TY_I1, DX_BIN_OR, dxilCmp(e->m, DX_ICMP_EQ, mode, dxilConstI32(e->m, 3u)),
                          dxilBinop(e->m, DX_TY_I1, DX_BIN_OR, dxilCmp(e->m, DX_ICMP_EQ, mode, dxilConstI32(e->m, 22u)),
                                    dxilBinop(e->m, DX_TY_I1, DX_BIN_OR, dxilCmp(e->m, DX_ICMP_EQ, mode, dxilConstI32(e->m, 23u)),
                                              dxilCmp(e->m, DX_ICMP_EQ, mode, dxilConstI32(e->m, 24u)), 0u), 0u), 0u);
  return dxilSelect(e->m, DX_TY_I32, is_1b,
                    dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, lo_b, dxilConstI32(e->m, 3u), 0u),
                    dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, lo_b, dxilConstI32(e->m, 1u), 0u), dxilConstI32(e->m, 1u), 0u));
}
// Dynamic V# buffer_load_format_*: parts[0..cnt) in bounds; oobv[0..cnt) the value of an out-of-bounds element
// (g_fetch selects from zeros: a ONE selector still reads 1 / 1.0f). A uniform-ish branch keeps the legacy lowering
// for a legacy format whose read components the selector passes through (no missing w read); every other V# takes
// the full decode. Control continues in a new block (e->blk_exit[v2_bb]).
static void dxEmitTableLoad(DxEmit *e, const DxVal w[4], const DxBufInfo *bi, unsigned cnt, uint32_t v2_bb, DxVal parts[4], DxVal oobv[4]);
static void dxEmitDynFormatLoad(DxEmit *e, const DxVal w[4], const DxBufInfo *bi, unsigned cnt, uint32_t v2_bb,
                                DxVal parts[4], DxVal oobv[4]) {
  if (dxLean() & LEAN_TABLE) { dxEmitTableLoad(e, w, bi, cnt, v2_bb, parts, oobv); return; }
  DxVal c0 = dxilConstI32(e->m, 0u);
  DxVal fmt = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, w[3], dxilConstI32(e->m, 12u), 0u), dxilConstI32(e->m, 0x7fu), 0u);
  DxVal sel = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, w[3], dxilConstI32(e->m, 0xfffu), 0u);
  DxVal mode = dxFmtToMode(e, fmt);
  uint32_t selm = (1u << (3u * cnt)) - 1u;
  DxVal fast = dxilBinop(e->m, DX_TY_I1, DX_BIN_AND, dxFmtIn(e, fmt, DXFS_LEGACY),
                         dxilCmp(e->m, DX_ICMP_EQ, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, sel, dxilConstI32(e->m, selm), 0u),
                                 dxilConstI32(e->m, 0xfacu & selm)), 0u);
  if (cnt == 4u) fast = dxilBinop(e->m, DX_TY_I1, DX_BIN_AND, fast, dxModeInMask(e, mode, (1u << 5) | 0x4000C080u | 0x00070300u), 0u);
  uint32_t fb = dxilAddBlock(e->m), sb = dxilAddBlock(e->m), jb = dxilAddBlock(e->m);
  dxilCondBr(e->m, fast, fb, sb);

  // Legacy (unchanged arithmetic): the R86-24a fast path.
  dxilSetBlock(e->m, fb);
  DxVal raw[4] = { c0, c0, c0, c0 }, pf[4];
  unsigned nraw = (cnt == 1u) ? 1u : (cnt == 2u) ? 2u : 4u;
  dxGuestRawLoad(e, bi->at64, nraw, 1, raw);
  dxUnpackTypedRaw(e, mode, cnt, dxTypedSubIdx(e, mode, bi->at64), raw[0], raw[1], raw[2], raw[3], pf);
  uint32_t fb_end = dxilCurBlock(e->m);
  dxilBr(e->m, jb);

  // Any format and selector.
  dxilSetBlock(e->m, sb);
  DxVal W[4] = { c0, c0, c0, c0 }, lg[4], pk[4], v[4], ps[4], po[4];
  dxGuestRawLoad(e, bi->at64, 4u, 1, W);
  DxVal legacy = dxFmtIn(e, fmt, DXFS_LEGACY), scaled = dxFmtIn(e, fmt, DXFS_SCALED);
  DxVal ss = dxFmtIn(e, fmt, DXFS_SSCALED), packed = dxFmtIn(e, fmt, DXFS_PACKED);
  DxVal whole = dxFmtIn(e, fmt, DXFS_INT), four = dxFmtIn(e, fmt, DXFS_FOUR);
  DxVal mode2 = dxFmtToMode(e, dxSelI32(e, scaled, dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, fmt, dxilConstI32(e->m, 2u), 0u), fmt));
  if (dxLean() & LEAN_FORMAT) {
    // The values of the kind that is not there are never chosen below.
    DxArms a, b;
    DxVal none[4] = { c0, c0, c0, c0 }, t = dxilCmp(e->m, DX_ICMP_EQ, c0, c0), f = dxilCmp(e->m, DX_ICMP_NE, c0, c0);
    dxArmsOpen(e, &a);
    uint32_t no = dxArmIf(e, packed);
    dxArmsOpen(e, &b);
    for (unsigned i = 0; i < 4u; i++) {   // 10_10_10_2 (44..) and 2_10_10_10 (50..) as unorm and snorm: the layout and the kind are constants
      uint32_t on = dxArmIf(e, dxilCmp(e->m, DX_ICMP_EQ, fmt, dxilConstI32(e->m, (i & 2u ? 44u : 50u) + (i & 1u))));
      DxPackedSel ps1 = { f, f, i & 2u ? t : f, dxilConstI32(e->m, i & 1u) };
      dxDecodePackedDyn(e, &ps1, W[0], pk);
      dxArmEnd(e, &b, pk);
      dxilSetBlock(e->m, on);
    }
    DxPackedSel psel = dxPackedSel(e, fmt);
    dxDecodePackedDyn(e, &psel, W[0], pk);
    dxArmEnd(e, &b, pk);
    dxArmsJoin(e, &b, 4u, pk);
    dxArmEnd(e, &a, pk);
    dxilSetBlock(e->m, no);
    dxArmEnd(e, &a, none);
    dxArmsJoin(e, &a, 4u, pk);
    dxArmsOpen(e, &a);
    no = dxArmIf(e, dxilBinop(e->m, DX_TY_I1, DX_BIN_OR, legacy, scaled, 0u));
    dxUnpackTypedRaw(e, mode2, 4u, dxTypedSubIdx(e, mode2, bi->at64), W[0], W[1], W[2], W[3], lg);
    dxArmEnd(e, &a, lg);
    dxilSetBlock(e->m, no);
    dxArmEnd(e, &a, none);
    dxArmsJoin(e, &a, 4u, lg);
  } else {
    dxUnpackTypedRaw(e, mode2, 4u, dxTypedSubIdx(e, mode2, bi->at64), W[0], W[1], W[2], W[3], lg);
    DxPackedSel psel = dxPackedSel(e, fmt);
    dxDecodePackedDyn(e, &psel, W[0], pk);
  }
  DxVal any = dxilBinop(e->m, DX_TY_I1, DX_BIN_OR, dxilBinop(e->m, DX_TY_I1, DX_BIN_OR, legacy, scaled, 0u), packed, 0u);
  DxVal one = dxSelK(e, whole, 1u, dxilConstI32(e->m, 0x3f800000u));
  for (unsigned k = 0; k < 4u; k++) {
    DxVal cv = dxSelI32(e, ss, dxFromF32(e, dxilCast(e->m, DX_TY_FLOAT, DX_CAST_SITOFP, lg[k])),
                        dxFromF32(e, dxilCast(e->m, DX_TY_FLOAT, DX_CAST_UITOFP, lg[k])));
    v[k] = dxSelI32(e, any, dxSelI32(e, packed, pk[k], dxSelI32(e, scaled, cv, lg[k])), c0);
  }
  v[3] = dxSelI32(e, dxilBinop(e->m, DX_TY_I1, DX_BIN_AND, any, dxilCmp(e->m, DX_ICMP_EQ, dxilCast(e->m, DX_TY_I32, DX_CAST_ZEXT, four), c0), 0u), one, v[3]);
  for (unsigned k = 0; k < cnt; k++) {
    DxVal sk = dxSelField(e, sel, k);
    ps[k] = dxDstSel(e, sk, v, one);
    po[k] = dxSelI32(e, dxilCmp(e->m, DX_ICMP_EQ, sk, dxilConstI32(e->m, 1u)), one, c0);
  }
  uint32_t sb_end = dxilCurBlock(e->m);
  dxilBr(e->m, jb);

  dxilSetBlock(e->m, jb);
  for (unsigned k = 0; k < cnt; k++) {
    parts[k] = dxilPhi(e->m, DX_TY_I32);
    dxilPhiAdd(e->m, parts[k], pf[k], fb_end);
    dxilPhiAdd(e->m, parts[k], ps[k], sb_end);
    oobv[k] = dxilPhi(e->m, DX_TY_I32);
    dxilPhiAdd(e->m, oobv[k], c0, fb_end);
    dxilPhiAdd(e->m, oobv[k], po[k], sb_end);
  }
  e->blk_exit[v2_bb] = jb;
}

// g_f2u / g_f2i (prelude.metal): saturating, NaN -> 0.
static DxVal dxF2uSat(DxEmit *e, DxVal f) {
  DxVal big = dxilCmp(e->m, DX_FCMP_OGE, f, dxilConstF32(e->m, 4294967296.0f));
  DxVal pos = dxilCmp(e->m, DX_FCMP_OGT, f, dxilConstF32(e->m, 0.0f));
  return dxSelK(e, big, ~0u, dxSelI32(e, pos, dxilCast(e->m, DX_TY_I32, DX_CAST_FPTOUI, f), dxilConstI32(e->m, 0u)));
}
static DxVal dxF2iSat(DxEmit *e, DxVal f) {
  DxVal big = dxilCmp(e->m, DX_FCMP_OGE, f, dxilConstF32(e->m, 2147483648.0f));
  DxVal neg = dxilCmp(e->m, DX_FCMP_OLT, f, dxilConstF32(e->m, -2147483648.0f));
  DxVal ord = dxilCmp(e->m, DX_FCMP_ORD, f, f);
  return dxSelK(e, big, 0x7fffffffu, dxSelK(e, neg, 0x80000000u, dxSelI32(e, ord, dxilCast(e->m, DX_TY_I32, DX_CAST_FPTOSI, f), dxilConstI32(e->m, 0u))));
}
// formats.metal g_toSmall: f32 bits -> an unsigned float of m + 5 bits (m = 5 or 6, run time), to nearest even.
static DxVal dxToSmall(DxEmit *e, DxVal u, DxVal m6) {
  DxVal c1 = dxilConstI32(e->m, 1u);
  DxVal ex = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, u, dxilConstI32(e->m, 23u), 0u), dxilConstI32(e->m, 255u), 0u);
  DxVal f = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, u, dxilConstI32(e->m, 0x7fffffu), 0u);
  DxVal m = dxSelK(e, m6, 6u, dxilConstI32(e->m, 5u));
  DxVal maxv = dxSelK(e, m6, 31u << 6, dxilConstI32(e->m, 31u << 5));
  DxVal nanv = dxSelK(e, m6, (31u << 6) | (1u << 5), dxilConstI32(e->m, (31u << 5) | (1u << 4)));
  DxVal e255 = dxilCmp(e->m, DX_ICMP_EQ, ex, dxilConstI32(e->m, 255u));
  DxVal is_nan = dxilBinop(e->m, DX_TY_I1, DX_BIN_AND, e255, dxilCmp(e->m, DX_ICMP_NE, f, dxilConstI32(e->m, 0u)), 0u);
  DxVal is_neg = dxilCmp(e->m, DX_ICMP_NE, dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, u, dxilConstI32(e->m, 31u), 0u), dxilConstI32(e->m, 0u));
  DxVal x5 = dxilBinop(e->m, DX_TY_I32, DX_BIN_SUB, ex, dxilConstI32(e->m, 112u), 0u);
  DxVal den = dxilCmp(e->m, DX_ICMP_SLE, x5, dxilConstI32(e->m, 0u));
  DxVal tiny = dxilCmp(e->m, DX_ICMP_SLT, x5, dxilBinop(e->m, DX_TY_I32, DX_BIN_SUB, dxilConstI32(e->m, (uint32_t)-1), m, 0u));
  DxVal sh0 = dxilBinop(e->m, DX_TY_I32, DX_BIN_SUB, dxilConstI32(e->m, 23u), m, 0u);
  DxVal shift = dxSelI32(e, den, dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, sh0, dxilBinop(e->m, DX_TY_I32, DX_BIN_SUB, c1, x5, 0u), 0u), sh0);
  DxVal full = dxSelI32(e, den, dxilBinop(e->m, DX_TY_I32, DX_BIN_OR, f, dxilConstI32(e->m, 0x800000u), 0u),
                        dxilBinop(e->m, DX_TY_I32, DX_BIN_OR, f, dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, x5, dxilConstI32(e->m, 23u), 0u), 0u));
  DxVal r = dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, full, shift, 0u);
  DxVal rest = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, full, dxilBinop(e->m, DX_TY_I32, DX_BIN_SUB, dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, c1, shift, 0u), c1, 0u), 0u);
  DxVal mid = dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, c1, dxilBinop(e->m, DX_TY_I32, DX_BIN_SUB, shift, c1, 0u), 0u);
  DxVal up = dxilBinop(e->m, DX_TY_I1, DX_BIN_OR, dxilCmp(e->m, DX_ICMP_UGT, rest, mid),
                       dxilBinop(e->m, DX_TY_I1, DX_BIN_AND, dxilCmp(e->m, DX_ICMP_EQ, rest, mid),
                                 dxilCmp(e->m, DX_ICMP_NE, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, r, c1, 0u), dxilConstI32(e->m, 0u)), 0u), 0u);
  r = dxCallBinI32(e, DXOP_UMIN, dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, r, dxilCast(e->m, DX_TY_I32, DX_CAST_ZEXT, up), 0u), maxv);
  return dxSelI32(e, is_nan, nanv, dxSelI32(e, is_neg, dxilConstI32(e->m, 0u), dxSelI32(e, e255, maxv, dxSelI32(e, tiny, dxilConstI32(e->m, 0u), r))));
}
// formats.metal g_encode1 + the g_put packing of a run-time packed format: the dword to store.
static DxVal dxEncodePackedDyn(DxEmit *e, const DxPackedSel *p, const DxVal x[4]) {
  DxVal acc = dxilConstI32(e->m, 0u);
  for (unsigned k = 0; k < 4u; k++) {
    DxVal off = dxPackedK(e, p, k, 0), bits = dxPackedK(e, p, k, 1);
    DxVal top = dxilBinop(e->m, DX_TY_I32, DX_BIN_SUB, dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, dxilConstI32(e->m, 1u), bits, 0u), dxilConstI32(e->m, 1u), 0u);
    DxVal half = dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, top, dxilConstI32(e->m, 1u), 0u);
    DxVal lo = dxilBinop(e->m, DX_TY_I32, DX_BIN_SUB, dxilConstI32(e->m, (uint32_t)-1), half, 0u);
    DxVal b2 = dxilCmp(e->m, DX_ICMP_EQ, bits, dxilConstI32(e->m, 2u)), b10 = dxilCmp(e->m, DX_ICMP_EQ, bits, dxilConstI32(e->m, 10u));
    DxVal xf = dxAsF32(e, x[k]);
    DxVal nan = dxilCmp(e->m, DX_FCMP_UNO, xf, xf);
    DxVal topf = dxilSelect(e->m, DX_TY_FLOAT, b2, dxilConstF32(e->m, 3.0f), dxSelF(e, b10, 1023.0f, 2047.0f));
    DxVal halff = dxilSelect(e->m, DX_TY_FLOAT, b2, dxilConstF32(e->m, 1.0f), dxSelF(e, b10, 511.0f, 1023.0f));
    DxVal un = dxilCast(e->m, DX_TY_I32, DX_CAST_FPTOUI, dxCallUnaryF32(e, DXOP_ROUND_NE, dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_MUL,
                 dxilSelect(e->m, DX_TY_FLOAT, nan, dxilConstF32(e->m, 0.0f), dxCallUnaryF32(e, DXOP_SATURATE, xf)), topf, 0u)));
    DxVal sn = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxilCast(e->m, DX_TY_I32, DX_CAST_FPTOSI, dxCallUnaryF32(e, DXOP_ROUND_NE,
                 dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_MUL, dxilSelect(e->m, DX_TY_FLOAT, nan, dxilConstF32(e->m, 0.0f),
                           dxCallBinF32(e, DXOP_FMIN, dxCallBinF32(e, DXOP_FMAX, xf, dxilConstF32(e->m, -1.0f)), dxilConstF32(e->m, 1.0f))), halff, 0u))), top, 0u);
    DxVal us = dxCallBinI32(e, DXOP_UMIN, dxF2uSat(e, xf), top);
    DxVal sc = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxCallBinI32(e, DXOP_IMIN, dxCallBinI32(e, DXOP_IMAX, dxF2iSat(e, xf), lo), half), top, 0u);
    DxVal ui = dxCallBinI32(e, DXOP_UMIN, x[k], top);
    DxVal si = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxCallBinI32(e, DXOP_IMIN, dxCallBinI32(e, DXOP_IMAX, x[k], lo), half), top, 0u);
    DxVal fl = dxToSmall(e, x[k], dxilCmp(e->m, DX_ICMP_EQ, bits, dxilConstI32(e->m, 11u)));
    DxVal n = p->num;
#define DXNUM(K) dxilCmp(e->m, DX_ICMP_EQ, n, dxilConstI32(e->m, K))
    DxVal c = dxSelI32(e, DXNUM(DXF_UNORM), un, dxSelI32(e, DXNUM(DXF_SNORM), sn, dxSelI32(e, DXNUM(DXF_USCALED), us,
              dxSelI32(e, DXNUM(DXF_SSCALED), sc, dxSelI32(e, DXNUM(DXF_UINT), ui, dxSelI32(e, DXNUM(DXF_SINT), si, fl))))));
#undef DXNUM
    if (k == 3u) c = dxSelI32(e, dxilBinop(e->m, DX_TY_I1, DX_BIN_OR, p->is6, p->is7, 0u), dxilConstI32(e->m, 0u), c);
    acc = dxilBinop(e->m, DX_TY_I32, DX_BIN_OR, acc, dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, c, off, 0u), 0u);
  }
  return acc;
}

// R86-69: Static CB/BUF minimum-length specialization helpers (.st.classes, XNATIVE_GPUC_MIN_BUF_SIZE).
static uint32_t dxMinBufBytes(DxEmit *e, uint32_t ridx) {
  if (!e->vp || e->vp->specialize != VARIANT_MSC_SLOT_CLASSES) return 0u;
  if (shaderGpucR69OffMask() & V2_R69_MIN_BUF_SIZE) return 0u;
  if (ridx >= e->abi->n_res_heap) return 0u;
  const DxilResEntry *re = &e->abi->res_heap[ridx];
  uint32_t cap = 0u;
  if (re->kind == DX_BIND_CB || re->kind == DX_BIND_CB_RAW) cap = 0x3fffff00u;
  else if (re->kind == DX_BIND_RAW_SRV || re->kind == DX_BIND_RAW_UAV) cap = 0x7fffff00u;
  else return 0u;
  uint32_t mb = vproofLookupMinBuf(e->vp, re->bp_slot, re->user_word, re->first_byte);
  if (!mb && (e->vp->guess & V2_GUESS_SIZES)) mb = cap;   // dxCommitMinBytes writes down what is needed, and the bind looks
  return mb > cap ? cap : mb;
}

static void dxCommitMinBytes(DxEmit *e, uint32_t ridx, uint32_t need_bytes) {
  if (ridx >= e->abi->n_res_heap || need_bytes == 0u) return;
  if (need_bytes > e->abi->res_heap[ridx].min_bytes)
    e->abi->res_heap[ridx].min_bytes = need_bytes;
  e->abi->flags |= DXIL_ABI_F_MIN_BUF_SIZE;
}

static int dxTryStaticBufOff(DxEmit *e, V2Val vidx_v, V2Val voff_v, V2Val soff_v, uint32_t imm_off, uint32_t *out_off) {
  uint32_t cvidx = 0u, cvoff = 0u, csoff = 0u;
  if (!dxTryConstU32(e, vidx_v, &cvidx) || cvidx != 0u) return 0;
  if (!dxTryConstU32(e, voff_v, &cvoff)) return 0;
  if (!dxTryConstU32(e, soff_v, &csoff)) return 0;
  uint64_t sum = (uint64_t)cvoff + (uint64_t)csoff + (uint64_t)imm_off;
  if (sum > 0x7fffff00ull) return 0; // strictly prevent uint32 overflow/wrap
  *out_off = (uint32_t)sum;
  return 1;
}

static void dxEmitCbLoad(DxEmit *e, const V2Inst *in) {
  unsigned cnt = in->aux0 & 0xffu;
  unsigned off = (unsigned)in->imm64;
  V2Val hval = e->fn->args[in->arg_off];
  uint32_t bp_slot = (hval < e->fn->nval) ? e->v_bp_slot[hval] : UINT32_MAX;
  if (bp_slot == UINT32_MAX || cnt == 0u || cnt > 16u) {
    dxFail(e, "CB_LOAD unresolved slot or cnt=%u", cnt);
    return;
  }
  DxVal parts[16];
  if (bp_slot == DX_SLOT_DYN) {
    dxilAddSfi0(e->m, DX_SFI_INT64_OPS);
    DxVal *w = e->v_cb_vd[hval];
    DxVal hi16 = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, w[1], dxilConstI32(e->m, 0xffffu), 0u);
    DxVal base64 = dxilBinop(e->m, DX_TY_I64, DX_BIN_OR, dxilCast(e->m, DX_TY_I64, DX_CAST_ZEXT, w[0]),
                             dxilBinop(e->m, DX_TY_I64, DX_BIN_SHL, dxilCast(e->m, DX_TY_I64, DX_CAST_ZEXT, hi16), dxilConstI64(e->m, 32ull), 0u), 0u);
    DxVal stride = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, w[1], dxilConstI32(e->m, 16u), 0u), dxilConstI32(e->m, 0x3fffu), 0u);
    DxVal w2_64 = dxilCast(e->m, DX_TY_I64, DX_CAST_ZEXT, w[2]);
    DxVal tot64 = dxilSelect(e->m, DX_TY_I64, dxilCmp(e->m, DX_ICMP_NE, stride, dxilConstI32(e->m, 0u)),
                             dxilBinop(e->m, DX_TY_I64, DX_BIN_MUL, dxilCast(e->m, DX_TY_I64, DX_CAST_ZEXT, stride), w2_64, 0u), w2_64);
    DxVal rel32;
    if (in->aux1 == 1u) {
      rel32 = dxilConstI32(e->m, off);
    } else {
      DxVal dyn = dxGetVal(e, e->fn->args[in->arg_off + 1u]);
      rel32 = off ? dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, dyn, dxilConstI32(e->m, off), 0u) : dyn;
    }
    DxVal rel64 = dxilCast(e->m, DX_TY_I64, DX_CAST_ZEXT, rel32);
    DxVal ea64 = dxilBinop(e->m, DX_TY_I64, DX_BIN_ADD, base64, rel64, 0u);
    dxGuestRawLoad(e, ea64, cnt, in->uni < V2_UNI_SIMD32, parts);
    DxVal c0 = dxilConstI32(e->m, 0u);
    for (unsigned k = 0; k < cnt; k++) {
      DxVal end64 = dxilBinop(e->m, DX_TY_I64, DX_BIN_ADD, rel64, dxilConstI64(e->m, (uint64_t)(k + 1u) * 4ull), 0u);
      parts[k] = dxilSelect(e->m, DX_TY_I32, dxilCmp(e->m, DX_ICMP_ULE, end64, tot64), parts[k], c0);
    }
    dxSetMultiRes(e, in->dst, parts, (uint8_t)cnt);
    return;
  }
  uint32_t dyn_const = 0u;
  int is_const_off = (in->aux1 == 1u) || (in->nargs >= 2u && dxTryConstU32(e, e->fn->args[in->arg_off + 1u], &dyn_const));
  uint64_t raw_off64 = (uint64_t)off + (uint64_t)(in->aux1 == 1u ? 0u : dyn_const);
  uint32_t base_byte = is_const_off ? (off + (in->aux1 == 1u ? 0u : dyn_const)) : 0u;
  uint64_t end64 = (uint64_t)(base_byte & ~3u) + (uint64_t)cnt * 4ull;
  if (is_const_off && end64 <= 0x3fffff00ull) {
    uint32_t ridx = (bp_slot == 0xfffeu)
      ? dxAllocResIdxEx(e, 0xfffeu, e->v_raw_uw[hval], e->v_raw_off[hval], DX_BIND_CB, 0u, 0u)
      : dxAllocResIdxEx(e, (uint16_t)bp_slot, 0xffffu, 0u, DX_BIND_CB, 0u, 0u);
    if (ridx == UINT32_MAX) return;
    DxVal h = (bp_slot == 0xfffeu)
      ? dxGetResHandleEx(e, 0xfffeu, e->v_raw_uw[hval], e->v_raw_off[hval], DX_BIND_CB, 0u, 0u)
      : dxGetResHandle(e, (uint16_t)bp_slot, DX_BIND_CB, 0u, 0u);
    uint32_t min_b = dxMinBufBytes(e, ridx);
    int elide = (min_b > 0u && raw_off64 <= 0x3fffff00ull && end64 > 0ull && end64 <= (uint64_t)min_b);
    DxVal cb_bytes = elide ? DX_VAL_NONE : dxGetBufSize(e, ridx);
    DxVal c0 = elide ? DX_VAL_NONE : dxilConstI32(e->m, 0u);
    if (elide) dxCommitMinBytes(e, ridx, (uint32_t)end64);
    uint32_t last_row = UINT32_MAX;
    DxVal last_cbr = DX_VAL_NONE;
    for (unsigned k = 0; k < cnt; k++) {
      uint32_t bo = (base_byte & ~3u) + k * 4u;
      uint32_t row = bo >> 4, lane = (bo >> 2) & 3u;
      if (row != last_row) {
        DxVal a[3] = { dxilConstI32(e->m, DXOP_CB_LOAD_LEGACY), h, dxilConstI32(e->m, row) };
        last_cbr = dxilCall(e->m, DX_FN_CB_LOAD_I32, a, 3u);
        last_row = row;
      }
      DxVal v = dxilExtract(e->m, DX_TY_I32, last_cbr, lane);
      if (elide) {
        parts[k] = v;
      } else {
        DxVal inb = dxilCmp(e->m, DX_ICMP_UGE, cb_bytes, dxilConstI32(e->m, bo + 4u));
        parts[k] = dxilSelect(e->m, DX_TY_I32, inb, v, c0);
      }
    }
  } else {
    uint32_t ridx = (bp_slot == 0xfffeu)
      ? dxAllocResIdxEx(e, 0xfffeu, e->v_raw_uw[hval], e->v_raw_off[hval], DX_BIND_CB_RAW, 0u, 0u)
      : dxAllocResIdxEx(e, (uint16_t)bp_slot, 0xffffu, 0u, DX_BIND_CB_RAW, 0u, 0u);
    if (ridx == UINT32_MAX) return;
    DxVal h = (bp_slot == 0xfffeu)
      ? dxGetResHandleEx(e, 0xfffeu, e->v_raw_uw[hval], e->v_raw_off[hval], DX_BIND_CB_RAW, 0u, 0u)
      : dxGetResHandle(e, (uint16_t)bp_slot, DX_BIND_CB_RAW, 0u, 0u);
    DxVal cb_bytes = dxGetBufSize(e, ridx);
    DxVal c0 = dxilConstI32(e->m, 0u);
    DxVal u = dxilConstUndef(e->m, DX_TY_I32);
    DxVal bo_base;
    if (is_const_off) {
      bo_base = dxilConstI32(e->m, base_byte);
    } else {
      DxVal dyn = dxGetVal(e, e->fn->args[in->arg_off + 1u]);
      bo_base = off ? dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, dyn, dxilConstI32(e->m, off), 0u) : dyn;
    }
    DxVal bo_base_a = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, bo_base, dxilConstI32(e->m, ~3u), 0u);
    const int lean = (dxLean() & LEAN_RANGE) != 0u;
    DxVal base_ok = lean ? DX_VAL_NONE : dxilCmp(e->m, DX_ICMP_ULT, bo_base_a, cb_bytes);
    DxVal rem = lean ? DX_VAL_NONE : dxilBinop(e->m, DX_TY_I32, DX_BIN_SUB, cb_bytes, bo_base_a, 0u);
    for (unsigned k = 0; k < cnt; k += 4u) {
      unsigned chunk = (cnt - k >= 4u) ? 4u : (cnt - k);
      DxVal bo_k = k ? dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, bo_base_a, dxilConstI32(e->m, k * 4u), 0u) : bo_base_a;
      DxVal inb0 = lean ? dxInRange(e, ridx, bo_base_a, (k + 1u) * 4u) : dxilBinop(e->m, DX_TY_I1, DX_BIN_AND, base_ok,
                             dxilCmp(e->m, DX_ICMP_UGE, rem, dxilConstI32(e->m, (k + 1u) * 4u)), 0u);
      DxVal safe_off = dxilSelect(e->m, DX_TY_I32, inb0, bo_k, c0);
      uint8_t mask = (uint8_t)((1u << chunk) - 1u);
      DxVal a[6] = { dxilConstI32(e->m, DXOP_RAW_BUF_LOAD), h, safe_off, u, dxilConstI8(e->m, mask), dxilConstI32(e->m, 4u) };
      DxVal res = dxilCall(e->m, DX_FN_RAW_BUF_LOAD_I32, a, 6u);
      for (unsigned j = 0; j < chunk; j++) {
        DxVal inb_j = (j == 0u) ? inb0 : lean ? dxInRange(e, ridx, bo_base_a, (k + j + 1u) * 4u)
          : dxilBinop(e->m, DX_TY_I1, DX_BIN_AND, base_ok,
                      dxilCmp(e->m, DX_ICMP_UGE, rem, dxilConstI32(e->m, (k + j + 1u) * 4u)), 0u);
        parts[k + j] = dxilSelect(e->m, DX_TY_I32, inb_j, dxilExtract(e->m, DX_TY_I32, res, j), c0);
      }
    }
  }
  dxSetMultiRes(e, in->dst, parts, (uint8_t)cnt);
}

static void dxMarkBufUav(DxEmit *e, uint32_t bp_slot, uint16_t uw, uint32_t off, uint8_t flags) {
  if (bp_slot < e->bp->nslots) {
    if (e->bp_uav_buf) e->bp_uav_buf[bp_slot] |= flags;
  } else if (bp_slot == 0xfffeu) {
    for (uint32_t i = 0; i < e->n_raw_uav_bufs; i++) {
      if (e->raw_uav_bufs[i].uw == uw && e->raw_uav_bufs[i].off == off) {
        e->raw_uav_bufs[i].flags |= flags;
        return;
      }
    }
    if (e->n_raw_uav_bufs < 64u) {
      e->raw_uav_bufs[e->n_raw_uav_bufs].uw = uw;
      e->raw_uav_bufs[e->n_raw_uav_bufs].off = off;
      e->raw_uav_bufs[e->n_raw_uav_bufs].flags = flags;
      e->n_raw_uav_bufs++;
    }
  } else if (flags & 2u) {
    e->has_dyn_buf_atomic = 1;
  }
}

static uint8_t dxBufUavFlags(const DxEmit *e, uint32_t bp_slot, uint16_t uw, uint32_t off) {
  if (bp_slot < e->bp->nslots) return e->bp_uav_buf ? e->bp_uav_buf[bp_slot] : 0u;
  if (bp_slot == 0xfffeu) {
    for (uint32_t i = 0; i < e->n_raw_uav_bufs; i++) {
      if (e->raw_uav_bufs[i].uw == uw && e->raw_uav_bufs[i].off == off) return e->raw_uav_bufs[i].flags;
    }
  }
  return 0u;
}

static void dxEmitRawBufLoadGuarded(DxEmit *e, uint32_t ridx, DxVal h, DxVal off, unsigned cnt, DxVal parts[4]) {
  const int lean = (dxLean() & LEAN_RANGE) != 0u;
  DxVal buf_bytes = dxGetBufSize(e, ridx);
  DxVal c0 = dxilConstI32(e->m, 0u);
  DxVal off_ok = lean ? DX_VAL_NONE : dxilCmp(e->m, DX_ICMP_ULT, off, buf_bytes);
  DxVal rem = lean ? DX_VAL_NONE : dxilBinop(e->m, DX_TY_I32, DX_BIN_SUB, buf_bytes, off, 0u);
  DxVal inb0 = lean ? dxInRange(e, ridx, off, 4u)
             : dxilBinop(e->m, DX_TY_I1, DX_BIN_AND, off_ok, dxilCmp(e->m, DX_ICMP_UGE, rem, dxilConstI32(e->m, 4u)), 0u);
  DxVal safe_off = dxilSelect(e->m, DX_TY_I32, inb0, off, c0);
  uint8_t mask = (uint8_t)((1u << cnt) - 1u);
  DxVal a[6] = {
    dxilConstI32(e->m, DXOP_RAW_BUF_LOAD), h, safe_off,
    dxilConstUndef(e->m, DX_TY_I32), dxilConstI8(e->m, mask), dxilConstI32(e->m, 4u)
  };
  DxVal res = dxilCall(e->m, DX_FN_RAW_BUF_LOAD_I32, a, 6u);
  for (unsigned k = 0; k < cnt; k++) {
    DxVal inb_k = (k == 0u) ? inb0 : lean ? dxInRange(e, ridx, off, (k + 1u) * 4u)
      : dxilBinop(e->m, DX_TY_I1, DX_BIN_AND, off_ok,
                  dxilCmp(e->m, DX_ICMP_UGE, rem, dxilConstI32(e->m, (k + 1u) * 4u)), 0u);
    parts[k] = dxilSelect(e->m, DX_TY_I32, inb_k, dxilExtract(e->m, DX_TY_I32, res, k), c0);
  }
}

static void dxEmitRawBufStoreGuarded(DxEmit *e, uint32_t ridx, DxVal h, DxVal off,
                                     const DxVal dv[4], unsigned cnt, V2Val exec_v, uint32_t v2_bb) {
  DxVal buf_bytes = dxGetBufSize(e, ridx);
  DxVal u32_undef = dxilConstUndef(e->m, DX_TY_I32);
  DxVal off_ok = dxilCmp(e->m, DX_ICMP_ULT, off, buf_bytes);
  DxVal rem = dxilBinop(e->m, DX_TY_I32, DX_BIN_SUB, buf_bytes, off, 0u);
  int exec_always = dxExecAlways(e, exec_v, v2_bb);
  DxVal ev = exec_always ? DX_VAL_NONE : dxGetVal(e, exec_v);
  DxVal all_inb = dxilBinop(e->m, DX_TY_I1, DX_BIN_AND, off_ok,
                            dxilCmp(e->m, DX_ICMP_UGE, rem, dxilConstI32(e->m, cnt * 4u)), 0u);
  DxVal fast_cond = exec_always ? all_inb : dxilBinop(e->m, DX_TY_I1, DX_BIN_AND, ev, all_inb, 0u);
  if (cnt == 1u) {
    uint32_t st_bb = dxilAddBlock(e->m), cont_bb = dxilAddBlock(e->m);
    dxilCondBr(e->m, fast_cond, st_bb, cont_bb);
    dxilSetBlock(e->m, st_bb);
    DxVal a[10] = {
      dxilConstI32(e->m, DXOP_RAW_BUF_STORE), h, off, u32_undef,
      dv[0], u32_undef, u32_undef, u32_undef, dxilConstI8(e->m, 1u), dxilConstI32(e->m, 4u)
    };
    dxilCall(e->m, DX_FN_RAW_BUF_STORE_I32, a, 10u);
    dxilBr(e->m, cont_bb);
    dxilSetBlock(e->m, cont_bb);
    e->blk_exit[v2_bb] = cont_bb;
    return;
  }
  uint32_t fast_bb = dxilAddBlock(e->m), slow_chk_bb = dxilAddBlock(e->m), cont_bb = dxilAddBlock(e->m);
  dxilCondBr(e->m, fast_cond, fast_bb, slow_chk_bb);
  dxilSetBlock(e->m, fast_bb);
  {
    uint8_t mask = (uint8_t)((1u << cnt) - 1u);
    DxVal a[10] = {
      dxilConstI32(e->m, DXOP_RAW_BUF_STORE), h, off, u32_undef,
      dv[0], dv[1], dv[2], dv[3], dxilConstI8(e->m, mask), dxilConstI32(e->m, 4u)
    };
    dxilCall(e->m, DX_FN_RAW_BUF_STORE_I32, a, 10u);
    dxilBr(e->m, cont_bb);
  }
  dxilSetBlock(e->m, slow_chk_bb);
  DxVal any_inb = dxilBinop(e->m, DX_TY_I1, DX_BIN_AND, off_ok,
                            dxilCmp(e->m, DX_ICMP_UGE, rem, dxilConstI32(e->m, 4u)), 0u);
  DxVal slow_cond = exec_always ? any_inb : dxilBinop(e->m, DX_TY_I1, DX_BIN_AND, ev, any_inb, 0u);
  uint32_t slow_bb = dxilAddBlock(e->m);
  dxilCondBr(e->m, slow_cond, slow_bb, cont_bb);
  dxilSetBlock(e->m, slow_bb);
  for (unsigned k = 0; k < cnt - 1u; k++) {
    if (k > 0u) {
      uint32_t k_bb = dxilAddBlock(e->m);
      dxilCondBr(e->m, dxilCmp(e->m, DX_ICMP_UGE, rem, dxilConstI32(e->m, (k + 1u) * 4u)), k_bb, cont_bb);
      dxilSetBlock(e->m, k_bb);
    }
    DxVal ko = k ? dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, off, dxilConstI32(e->m, k * 4u), 0u) : off;
    DxVal a[10] = {
      dxilConstI32(e->m, DXOP_RAW_BUF_STORE), h, ko, u32_undef,
      dv[k], u32_undef, u32_undef, u32_undef, dxilConstI8(e->m, 1u), dxilConstI32(e->m, 4u)
    };
    dxilCall(e->m, DX_FN_RAW_BUF_STORE_I32, a, 10u);
  }
  dxilBr(e->m, cont_bb);
  dxilSetBlock(e->m, cont_bb);
  e->blk_exit[v2_bb] = cont_bb;
}

static void dxEmitCoherentRawBufLoad(DxEmit *e, uint32_t ridx, DxVal h, DxVal off, unsigned cnt, V2Val exec_v, V2Val dst_v, uint32_t v2_bb) {
  DxVal buf_bytes = dxGetBufSize(e, ridx);
  DxVal u = dxilConstUndef(e->m, DX_TY_I32), c0 = dxilConstI32(e->m, 0u);
  DxVal boff_a = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, off, dxilConstI32(e->m, ~3u), 0u);
  DxVal off_ok = dxilCmp(e->m, DX_ICMP_ULT, boff_a, buf_bytes);
  DxVal rem = dxilBinop(e->m, DX_TY_I32, DX_BIN_SUB, buf_bytes, boff_a, 0u);
  int ex_ok = (exec_v == V2_VAL_NONE) || dxExecAlways(e, exec_v, v2_bb);
  DxVal ev = ex_ok ? DX_VAL_NONE : dxGetVal(e, exec_v);
  DxVal parts[4];
  for (unsigned k = 0; k < cnt; k++) {
    DxVal inb_k = dxilBinop(e->m, DX_TY_I1, DX_BIN_AND, off_ok,
                            dxilCmp(e->m, DX_ICMP_UGE, rem, dxilConstI32(e->m, (k + 1u) * 4u)), 0u);
    DxVal cond_k = ex_ok ? inb_k : dxilBinop(e->m, DX_TY_I1, DX_BIN_AND, ev, inb_k, 0u);
    uint32_t pre_bb = dxilCurBlock(e->m), op_bb = dxilAddBlock(e->m), cont_bb = dxilAddBlock(e->m);
    dxilCondBr(e->m, cond_k, op_bb, cont_bb);
    dxilSetBlock(e->m, op_bb);
    DxVal ko = k ? dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, boff_a, dxilConstI32(e->m, k * 4u), 0u) : boff_a;
    DxVal a[7] = { dxilConstI32(e->m, DXOP_ATOMIC_BINOP), h, dxilConstI32(e->m, 2u /*OR*/), ko, u, u, c0 };
    DxVal av = dxilCall(e->m, DX_FN_ATOMIC_BINOP_I32, a, 7u);
    dxilBr(e->m, cont_bb);
    dxilSetBlock(e->m, cont_bb);
    e->blk_exit[v2_bb] = cont_bb;
    DxVal phi = dxilPhi(e->m, DX_TY_I32);
    dxilPhiAdd(e->m, phi, av, op_bb);
    dxilPhiAdd(e->m, phi, c0, pre_bb);
    parts[k] = phi;
  }
  dxSetMultiRes(e, dst_v, parts, (uint8_t)cnt);
}

static void dxGuestCoherentLoad1(DxEmit *e, DxVal ea64, V2Val exec_v, DxVal extra_cond, V2Val dst_v, uint32_t v2_bb) {
  DxVal hw = DX_VAL_NONE, boff = DX_VAL_NONE, in_ap = DX_VAL_NONE;
  dxGuestBandHandle(e, ea64, 1, 1, &hw, &boff, &in_ap);
  DxVal ok = (extra_cond != DX_VAL_NONE) ? extra_cond : dxilConstI1(e->m, true);
  if (exec_v != V2_VAL_NONE && !dxExecAlways(e, exec_v, v2_bb))
    ok = dxilBinop(e->m, DX_TY_I1, DX_BIN_AND, ok, dxGetVal(e, exec_v), 0u);
  DxVal is_ro = dxilConstI1(e->m, false);
  if (e->fn->has_getpc && e->fn->c->p->words > 0u) {
    DxVal tag = dxilBinop(e->m, DX_TY_I64, DX_BIN_AND,
                          dxilBinop(e->m, DX_TY_I64, DX_BIN_LSHR, ea64, dxilConstI64(e->m, 40ull), 0u),
                          dxilConstI64(e->m, 0xffull), 0u);
    is_ro = dxilCmp(e->m, DX_ICMP_EQ, tag, dxilConstI64(e->m, 0xc5ull));
  }
  DxVal use_atom = dxilBinop(e->m, DX_TY_I1, DX_BIN_AND, in_ap,
                             dxilBinop(e->m, DX_TY_I1, DX_BIN_XOR, is_ro, dxilConstI1(e->m, true), 0u), 0u);
  uint32_t pre_bb = dxilCurBlock(e->m);
  uint32_t ok_bb = dxilAddBlock(e->m), atom_bb = dxilAddBlock(e->m), slow_bb = dxilAddBlock(e->m), cont_bb = dxilAddBlock(e->m);
  dxilCondBr(e->m, ok, ok_bb, cont_bb);
  dxilSetBlock(e->m, ok_bb);
  dxilCondBr(e->m, use_atom, atom_bb, slow_bb);
  dxilSetBlock(e->m, atom_bb);
  DxVal boff_a = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, boff, dxilConstI32(e->m, ~3u), 0u);
  DxVal u = dxilConstUndef(e->m, DX_TY_I32), c0 = dxilConstI32(e->m, 0u);
  DxVal aa[7] = { dxilConstI32(e->m, DXOP_ATOMIC_BINOP), hw, dxilConstI32(e->m, 2u /*OR*/), boff_a, u, u, c0 };
  DxVal av = dxilCall(e->m, DX_FN_ATOMIC_BINOP_I32, aa, 7u);
  dxilBr(e->m, cont_bb);
  dxilSetBlock(e->m, slow_bb);
  DxVal sv = c0;
  dxGuestRawLoad(e, ea64, 1u, 1, &sv);
  dxilBr(e->m, cont_bb);
  dxilSetBlock(e->m, cont_bb);
  e->blk_exit[v2_bb] = cont_bb;
  if (dst_v < e->fn->nval) {
    DxVal phi = dxilPhi(e->m, DX_TY_I32);
    dxilPhiAdd(e->m, phi, c0, pre_bb);
    dxilPhiAdd(e->m, phi, av, atom_bb);
    dxilPhiAdd(e->m, phi, sv, slow_bb);
    e->vmap[dst_v] = phi;
  }
}

#include "dxil_once.h"

// The reads of a descriptor out of memory, each with its own way from the four words; *room: the bytes left.
static void dxEmitDynBufDwordOld(DxEmit *e, const DxVal w[4], DxVal vidx, DxVal voff, DxVal soff, uint32_t imm_off, unsigned cnt, uint32_t v2_bb, DxVal parts[4], DxVal *room) {
  DxBufInfo bi = dxDecodeBufDesc(e, w, vidx, voff, soff, imm_off);
  *room = bi.room;
  if (cnt == 1u) {
    dxGuestRawLoad(e, bi.at64, 1u, 1, parts);
  } else {
    uint32_t pre_bb = dxilCurBlock(e->m);
    DxVal h = DX_VAL_NONE, boff = DX_VAL_NONE;
    dxGuestBandHandle(e, bi.at64, 0, 1, &h, &boff, NULL);
    uint32_t lin_bb = dxilAddBlock(e->m), sw_bb = dxilAddBlock(e->m), join_bb = dxilAddBlock(e->m);
    dxilCondBr(e->m, bi.is_swiz, sw_bb, lin_bb);
    dxilSetBlock(e->m, lin_bb);
    DxVal lin_p[4];
    dxGuestRawLoadAt(e, h, boff, bi.at64, cnt, lin_p);
    dxilBr(e->m, join_bb);
    dxilSetBlock(e->m, sw_bb);
    DxVal sw_p[4];
    DxVal step64 = e->fn->has_getpc ? dxilCast(e->m, DX_TY_I64, DX_CAST_ZEXT, bi.step) : DX_VAL_NONE;
    for (unsigned k = 0; k < cnt; k++) {
      DxVal boff_k = k ? dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, boff,
                                   dxilBinop(e->m, DX_TY_I32, DX_BIN_MUL, dxilConstI32(e->m, k), bi.step, 0u), 0u)
                       : boff;
      DxVal ea_k = (k && e->fn->has_getpc)
                   ? dxilBinop(e->m, DX_TY_I64, DX_BIN_ADD, bi.at64,
                               dxilBinop(e->m, DX_TY_I64, DX_BIN_MUL, dxilConstI64(e->m, (uint64_t)k), step64, 0u), 0u)
                   : bi.at64;
      dxGuestRawLoadAt(e, h, boff_k, ea_k, 1u, &sw_p[k]);
    }
    dxilBr(e->m, join_bb);
    dxilSetBlock(e->m, join_bb);
    e->blk_exit[v2_bb] = join_bb;
    if (e->band_cache_bb == pre_bb) e->band_cache_bb = join_bb;
    for (unsigned k = 0; k < cnt; k++) {
      DxVal phi = dxilPhi(e->m, DX_TY_I32);
      dxilPhiAdd(e->m, phi, lin_p[k], lin_bb);
      dxilPhiAdd(e->m, phi, sw_p[k], sw_bb);
      parts[k] = phi;
    }
  }
}

static void dxEmitDynBufDwordLoad(DxEmit *e, uint32_t iid, const DxVal w[4], DxVal vidx, DxVal voff, DxVal soff,
                                  uint32_t imm_off, unsigned cnt, V2Val exec_v, uint32_t v2_bb, V2Val dst_v) {
  if (e->has_dyn_buf_atomic && cnt == 1u) {
    DxBufInfo bi = dxDecodeBufDesc(e, w, vidx, voff, soff, imm_off);
    DxVal inb = dxilBinop(e->m, DX_TY_I1, DX_BIN_OR, bi.first, dxilCmp(e->m, DX_ICMP_ULE, dxilConstI32(e->m, 4u), bi.room), 0u);
    dxGuestCoherentLoad1(e, bi.at64, exec_v, inb, dst_v, v2_bb);
    return;
  }
  DxVal parts[4], room;
  const DxOnceAsk *once = dxOnceBatch(e, iid, v2_bb);
  if (e->failed) return;
  if (once) { memcpy(parts, once->parts, sizeof parts); room = once->room; }
  else dxEmitDynBufDwordOld(e, w, vidx, voff, soff, imm_off, cnt, v2_bb, parts, &room);
  DxVal c0 = dxilConstI32(e->m, 0u);
  int ex_ok = (exec_v == V2_VAL_NONE) || dxExecAlways(e, exec_v, v2_bb);
  DxVal ev = ex_ok ? DX_VAL_NONE : dxGetVal(e, exec_v);
  for (unsigned k = 0; k < cnt; k++) {
    DxVal ok = dxilCmp(e->m, DX_ICMP_ULE, dxilConstI32(e->m, (k + 1u) * 4u), room);
    if (!ex_ok) ok = dxilBinop(e->m, DX_TY_I1, DX_BIN_AND, ok, ev, 0u);
    parts[k] = dxilSelect(e->m, DX_TY_I32, ok, parts[k], c0);
  }
  dxSetMultiRes(e, dst_v, parts, (uint8_t)cnt);
}

static void dxEmitDynBufDwordStore(DxEmit *e, const DxVal w[4], DxVal vidx, DxVal voff, DxVal soff,
                                   uint32_t imm_off, const DxVal *dv, unsigned cnt, V2Val exec_v, uint32_t v2_bb) {
  DxBufInfo bi = dxDecodeBufDesc(e, w, vidx, voff, soff, imm_off);
  if (cnt == 1u) {
    DxVal inb = dxilCmp(e->m, DX_ICMP_ULE, dxilConstI32(e->m, 4u), bi.room);
    dxGuestRawStore(e, bi.at64, dv, 1u, 1, exec_v, inb, v2_bb);
    return;
  }
  uint32_t pre_bb = dxilCurBlock(e->m);
  DxVal h = DX_VAL_NONE, boff = DX_VAL_NONE, in_ap = DX_VAL_NONE;
  dxGuestBandHandle(e, bi.at64, 1, 1, &h, &boff, &in_ap);
  DxVal fast = dxilBinop(e->m, DX_TY_I1, DX_BIN_AND,
                         dxilBinop(e->m, DX_TY_I1, DX_BIN_XOR, bi.is_swiz, dxilConstI1(e->m, true), 0u),
                         dxilCmp(e->m, DX_ICMP_ULE, dxilConstI32(e->m, cnt * 4u), bi.room), 0u);
  uint32_t fast_bb = dxilAddBlock(e->m), slow_bb = dxilAddBlock(e->m), join_bb = dxilAddBlock(e->m);
  dxilCondBr(e->m, fast, fast_bb, slow_bb);
  dxilSetBlock(e->m, fast_bb);
  dxGuestRawStoreAt(e, h, boff, in_ap, dv, cnt, exec_v, DX_VAL_NONE, v2_bb);
  dxilBr(e->m, join_bb);
  dxilSetBlock(e->m, slow_bb);
  for (unsigned k = 0; k < cnt; k++) {
    DxVal boff_k = k ? dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, boff,
                                 dxilBinop(e->m, DX_TY_I32, DX_BIN_MUL, dxilConstI32(e->m, k), bi.step, 0u), 0u)
                     : boff;
    DxVal inb_k = dxilCmp(e->m, DX_ICMP_ULE, dxilConstI32(e->m, (k + 1u) * 4u), bi.room);
    dxGuestRawStoreAt(e, h, boff_k, in_ap, &dv[k], 1u, exec_v, inb_k, v2_bb);
  }
  dxilBr(e->m, join_bb);
  dxilSetBlock(e->m, join_bb);
  e->blk_exit[v2_bb] = join_bb;
  if (e->band_cache_bb == pre_bb) e->band_cache_bb = join_bb;
}

static void dxEmitBdLoad(DxEmit *e, const V2Inst *in, uint32_t iid, uint32_t v2_bb) {
  const Inst *inst = &e->fn->c->op[in->aux0].i;
  unsigned cnt = in->aux1 & 0xffu, imm_off = instField(inst, 0, 12);
  V2Val hval = e->fn->args[in->arg_off];
  uint32_t bp_slot = (hval < e->fn->nval) ? e->v_bp_slot[hval] : UINT32_MAX;
  if (bp_slot == UINT32_MAX || cnt == 0u || cnt > 4u) {
    dxFail(e, "BD_LOAD unresolved slot or cnt=%u", cnt);
    return;
  }
  DxVal vidx = dxGetVal(e, e->fn->args[in->arg_off + 1u]);
  DxVal voff = dxGetVal(e, e->fn->args[in->arg_off + 2u]);
  DxVal soff = dxGetVal(e, e->fn->args[in->arg_off + 3u]);
  if (bp_slot == DX_SLOT_DYN) {
    V2Val ev = (in->flags & V2_F_HAS_EXEC) ? e->fn->args[in->arg_off + in->nargs - 1u] : V2_VAL_NONE;
    dxEmitDynBufDwordLoad(e, iid, e->v_cb_vd[hval], vidx, voff, soff, imm_off, cnt, ev, v2_bb, in->dst);
    return;
  }
  uint16_t ruw = (bp_slot == 0xfffeu) ? e->v_raw_uw[hval] : 0xffffu;
  uint32_t roff = (bp_slot == 0xfffeu) ? e->v_raw_off[hval] : 0u;
  uint8_t uflags = dxBufUavFlags(e, bp_slot, ruw, roff);
  uint8_t bkind = (uflags != 0u) ? DX_BIND_RAW_UAV : DX_BIND_RAW_SRV;
  uint32_t ridx = dxAllocResIdxEx(e, (uint16_t)bp_slot, ruw, roff, bkind, 0u, 0u);
  if (ridx == UINT32_MAX) return;
  DxVal h = dxGetResHandleEx(e, (uint16_t)bp_slot, ruw, roff, bkind, 0u, 0u);
  DxVal off = dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, voff, soff, 0u);
  if (imm_off) off = dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, off, dxilConstI32(e->m, imm_off), 0u);
  uint32_t vc = 0u;
  if (!(dxTryConstU32(e, e->fn->args[in->arg_off + 1u], &vc) && vc == 0u)) {
    DxVal stride = (bp_slot < e->bp->nslots) ? dxGetUserWord(e, 128u + bp_slot) : dxGetUserWord(e, 256u + ridx);
    off = dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, off, dxilBinop(e->m, DX_TY_I32, DX_BIN_MUL, vidx, stride, 0u), 0u);
  }
  if (uflags & 2u) {
    V2Val ev = (in->flags & V2_F_HAS_EXEC) ? e->fn->args[in->arg_off + in->nargs - 1u] : V2_VAL_NONE;
    dxEmitCoherentRawBufLoad(e, ridx, h, off, cnt, ev, in->dst, v2_bb);
    return;
  }
  DxVal parts[4];
  uint32_t static_off = 0u, min_b = dxMinBufBytes(e, ridx);
  if (min_b > 0u &&
      dxTryStaticBufOff(e, e->fn->args[in->arg_off + 1u], e->fn->args[in->arg_off + 2u],
                        e->fn->args[in->arg_off + 3u], imm_off, &static_off) &&
      (uint64_t)static_off + (uint64_t)cnt * 4ull <= (uint64_t)min_b) {
    uint8_t mask = (uint8_t)((1u << cnt) - 1u);
    DxVal a[6] = {
      dxilConstI32(e->m, DXOP_RAW_BUF_LOAD), h, dxilConstI32(e->m, static_off),
      dxilConstUndef(e->m, DX_TY_I32), dxilConstI8(e->m, mask), dxilConstI32(e->m, 4u)
    };
    DxVal res = dxilCall(e->m, DX_FN_RAW_BUF_LOAD_I32, a, 6u);
    for (unsigned k = 0; k < cnt; k++) parts[k] = dxilExtract(e->m, DX_TY_I32, res, k);
    dxCommitMinBytes(e, ridx, (uint32_t)((uint64_t)static_off + (uint64_t)cnt * 4ull));
  } else {
    dxEmitRawBufLoadGuarded(e, ridx, h, off, cnt, parts);
  }
  dxSetMultiRes(e, in->dst, parts, (uint8_t)cnt);
}

static void dxEmitBdStore(DxEmit *e, const V2Inst *in, uint32_t v2_bb) {
  const Inst *inst = &e->fn->c->op[in->aux0].i;
  unsigned cnt = in->aux1 & 0xffu, imm_off = instField(inst, 0, 12);
  V2Val hval = e->fn->args[in->arg_off];
  uint32_t bp_slot = (hval < e->fn->nval) ? e->v_bp_slot[hval] : UINT32_MAX;
  if (bp_slot == UINT32_MAX || cnt == 0u || cnt > 4u) {
    dxFail(e, "BD_STORE unresolved slot or cnt=%u", cnt);
    return;
  }
  DxVal vidx = dxGetVal(e, e->fn->args[in->arg_off + 1u]);
  DxVal voff = dxGetVal(e, e->fn->args[in->arg_off + 2u]);
  DxVal soff = dxGetVal(e, e->fn->args[in->arg_off + 3u]);
  DxVal u32_undef = dxilConstUndef(e->m, DX_TY_I32);
  DxVal dv[4] = { u32_undef, u32_undef, u32_undef, u32_undef };
  for (unsigned k = 0; k < cnt; k++) dv[k] = dxGetVal(e, e->fn->args[in->arg_off + 4u + k]);
  V2Val exec_v = e->fn->args[in->arg_off + 4u + cnt];
  if (bp_slot == DX_SLOT_DYN) {
    dxEmitDynBufDwordStore(e, e->v_cb_vd[hval], vidx, voff, soff, imm_off, dv, cnt, exec_v, v2_bb);
    return;
  }
  uint16_t ruw = (bp_slot == 0xfffeu) ? e->v_raw_uw[hval] : 0xffffu;
  uint32_t roff = (bp_slot == 0xfffeu) ? e->v_raw_off[hval] : 0u;
  uint32_t ridx = dxAllocResIdxEx(e, (uint16_t)bp_slot, ruw, roff, DX_BIND_RAW_UAV, 0u, 0u);
  if (ridx == UINT32_MAX) return;
  DxVal h = dxGetResHandleEx(e, (uint16_t)bp_slot, ruw, roff, DX_BIND_RAW_UAV, 0u, 0u);
  DxVal off = dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, voff, soff, 0u);
  if (imm_off) off = dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, off, dxilConstI32(e->m, imm_off), 0u);
  uint32_t vc = 0u;
  if (!(dxTryConstU32(e, e->fn->args[in->arg_off + 1u], &vc) && vc == 0u)) {
    DxVal stride = (bp_slot < e->bp->nslots) ? dxGetUserWord(e, 128u + bp_slot) : dxGetUserWord(e, 256u + ridx);
    off = dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, off, dxilBinop(e->m, DX_TY_I32, DX_BIN_MUL, vidx, stride, 0u), 0u);
  }
  dxEmitRawBufStoreGuarded(e, ridx, h, off, dv, cnt, exec_v, v2_bb);
}

// Static, linear D16 descriptors are checked again at dispatch. The payload is
// packed in VGPR pairs even when the underlying format has 32-bit components.
// Keep native 16-bit pairs as bits (including signed zero and NaN payloads).
static void dxEmitD16(DxEmit *e, const V2Inst *in, uint32_t bb, uint32_t slot,
                      uint16_t uw, uint32_t offset, DxVal index) {
  const V2Val *av = e->fn->args + in->arg_off;
  unsigned n = in->aux1 & 255u, regs = (n + 1u) / 2u;
  int store = in->kind == V2_OP_BUF_STORE;
  const Inst *isa = &e->fn->c->op[in->aux0].i;
  uint32_t v;
  if (e->is_pixel || !e->fn->c->fastMath || slot == UINT32_MAX || isa->row->enc != E_MUBUF || (in->flags & V2_F_COHERENT) ||
      instField(isa, 0, 12) || !dxTryConstU32(e, av[5], &v) || v ||
      !dxTryConstU32(e, av[6], &v) || v || (!store && (n & 1u) && !(in->aux1 & 0x200u))) {
    dxFail(e, "D16 requires static linear descriptor");
    return;
  }
  uint8_t kind = store ? DX_BIND_TYPED_UAV : DX_BIND_TYPED_SRV;
  uint32_t ridx = dxAllocResIdxEx(e, (uint16_t)slot, uw, offset, kind, n, 0u);
  if (ridx == UINT32_MAX) return;
  DxVal h = dxGetResHandleEx(e, (uint16_t)slot, uw, offset, kind, n, 0u);
  DxilMod *m = e->m;
  DxVal info = dxGetUserWord(e, 256u + ridx);
  DxVal count = dxilBinop(m, DX_TY_I32, DX_BIN_AND, info, dxilConstI32(m, DX_D16_COUNT_MASK), 0);
  const uint8_t fixed = e->abi->res_heap[ridx].atomic_u32;   // by a fact, checked at the bind (dxTypedMiss): the other two ways are never taken
  DxVal fmt = dxTypedFixed(e->abi->res_heap[ridx].dim, fixed) ? dxilConstI32(m, fixed - DX_TB_D16 - 1u) : dxilBinop(m, DX_TY_I32, DX_BIN_LSHR, info, dxilConstI32(m, DX_D16_SHIFT), 0);
  DxVal valid = dxilCmp(m, DX_ICMP_ULT, index, count);
  V2Val exec = (in->flags & V2_F_HAS_EXEC) ? av[in->nargs - 1u] : V2_VAL_NONE;
  if (exec != V2_VAL_NONE && !dxExecAlways(e, exec, bb))
    valid = dxilBinop(m, DX_TY_I1, DX_BIN_AND, valid, dxGetVal(e, exec), 0);
  DxVal zero = dxilConstI32(m, 0), u = dxilConstUndef(m, DX_TY_I32);
  DxVal half_mask = dxilConstI32(m, 65535), shift = dxilConstI32(m, 16);
  DxVal old_hi = zero;
  if (!store && (n & 1u))
    old_hi = dxilBinop(m, DX_TY_I32, DX_BIN_AND, dxGetVal(e, av[7]), dxilConstI32(m, 0xffff0000u), 0);
  uint32_t entry = dxilCurBlock(m), choose = dxilAddBlock(m), scalar = dxilAddBlock(m);
  uint32_t packed = dxilAddBlock(m), wide = dxilAddBlock(m), join = dxilAddBlock(m);
  dxilCondBr(m, valid, choose, join);
  dxilSetBlock(m, choose);
  DxVal single = dxilCmp(m, DX_ICMP_EQ, fmt, dxilConstI32(m, DX_D16_R16));
  uint32_t other = dxilAddBlock(m);
  dxilCondBr(m, single, scalar, other);
  dxilSetBlock(m, other);
  dxilCondBr(m, dxilCmp(m, DX_ICMP_EQ, fmt, zero), packed, wide);

  // R16_{U,S}INT returns (X, 0, 0, 1) in bounds and all zero out of
  // bounds. A store writes X only, even for a four-component instruction.
  DxVal x16[2] = {zero, n == 4u ? dxilConstI32(m, 1u << 16) : zero};
  dxilSetBlock(m, scalar);
  DxVal off = dxilBinop(m, DX_TY_I32, DX_BIN_SHL, index, dxilConstI32(m, 1), 0);
  if (store) dxRawSubStoreInBlock(e, h, off, dxGetVal(e, av[7]), 1);
  else {
    DxVal aligned = dxilBinop(m, DX_TY_I32, DX_BIN_AND, off, dxilConstI32(m, ~3u), 0);
    DxVal a[] = {dxilConstI32(m, DXOP_RAW_BUF_LOAD), h, aligned, u, dxilConstI8(m, 1), dxilConstI32(m, 4)};
    DxVal raw = dxilCall(m, DX_FN_RAW_BUF_LOAD_I32, a, 6);
    DxVal which = dxilBinop(m, DX_TY_I32, DX_BIN_AND, index, dxilConstI32(m, 1), 0);
    DxVal sh = dxilBinop(m, DX_TY_I32, DX_BIN_MUL, which, shift, 0);
    DxVal low = dxilBinop(m, DX_TY_I32, DX_BIN_LSHR, dxilExtract(m, DX_TY_I32, raw, 0), sh, 0);
    x16[0] = dxilBinop(m, DX_TY_I32, DX_BIN_AND, low, half_mask, 0);
  }
  dxilBr(m, join);

  DxVal pairs[2] = {zero, zero}, converted[2] = {zero, zero};
  dxilSetBlock(m, packed);
  off = dxilBinop(m, DX_TY_I32, DX_BIN_MUL, index, dxilConstI32(m, 2u * n), 0);
  if (store) {
    DxVal a[] = {dxilConstI32(m, DXOP_RAW_BUF_STORE), h, off, u, dxGetVal(e, av[7]),
                 regs > 1u ? dxGetVal(e, av[8]) : u, u, u, dxilConstI8(m, (1u << regs) - 1u), dxilConstI32(m, 4)};
    dxilCall(m, DX_FN_RAW_BUF_STORE_I32, a, 10);
  } else {
    DxVal a[] = {dxilConstI32(m, DXOP_RAW_BUF_LOAD), h, off, u, dxilConstI8(m, (1u << regs) - 1u), dxilConstI32(m, 4)};
    DxVal raw = dxilCall(m, DX_FN_RAW_BUF_LOAD_I32, a, 6);
    for (unsigned k = 0; k < regs; k++) pairs[k] = dxilExtract(m, DX_TY_I32, raw, k);
  }
  dxilBr(m, join);

  dxilSetBlock(m, wide);
  DxVal full = dxilBinop(m, DX_TY_I32, DX_BIN_MUL, index, dxilConstI32(m, 4u * n), 0);
  DxVal mask = dxilConstI8(m, (1u << n) - 1u), align = dxilConstI32(m, 4);
  if (store) {
    DxVal sign = dxilCmp(m, DX_ICMP_EQ, fmt, dxilConstI32(m, DX_D16_SINT));
    DxVal a[] = {dxilConstI32(m, DXOP_RAW_BUF_STORE), h, full, u, u, u, u, u, mask, align};
    for (unsigned k = 0; k < n; k++) {
      DxVal word = dxGetVal(e, av[7u + k / 2u]);
      DxVal x = (k & 1u) ? dxilBinop(m, DX_TY_I32, DX_BIN_LSHR, word, shift, 0)
                         : dxilBinop(m, DX_TY_I32, DX_BIN_AND, word, half_mask, 0);
      a[4 + k] = dxilSelect(m, DX_TY_I32, sign, dxSext16(e, x), x);
    }
    dxilCall(m, DX_FN_RAW_BUF_STORE_I32, a, 10);
  } else {
    DxVal a[] = {dxilConstI32(m, DXOP_RAW_BUF_LOAD), h, full, u, mask, align};
    DxVal raw = dxilCall(m, DX_FN_RAW_BUF_LOAD_I32, a, 6);
    for (unsigned k = 0; k < n; k++) {
      DxVal bits = dxilExtract(m, DX_TY_I32, raw, k);
      if (k & 1u) {
        DxVal hi = dxilBinop(m, DX_TY_I32, DX_BIN_SHL, bits, shift, 0);
        converted[k/2] = dxilBinop(m, DX_TY_I32, DX_BIN_OR, converted[k/2], hi, 0);
      } else converted[k/2] = dxilBinop(m, DX_TY_I32, DX_BIN_AND, bits, half_mask, 0);
    }
  }
  dxilBr(m, join);
  dxilSetBlock(m, join);
  e->blk_exit[bb] = join;
  if (!store) {
    DxVal result[2];
    for (unsigned k = 0; k < regs; k++) {
      result[k] = dxilPhi(m, DX_TY_I32);
      dxilPhiAdd(m, result[k], zero, entry);
      dxilPhiAdd(m, result[k], pairs[k], packed);
      dxilPhiAdd(m, result[k], x16[k], scalar);
      dxilPhiAdd(m, result[k], converted[k], wide);
    }
    if (n & 1u) result[regs-1] = dxilBinop(m, DX_TY_I32, DX_BIN_OR, result[regs-1], old_hi, 0);
    dxSetMultiRes(e, in->dst, result, (uint8_t)regs);
  }
}

static void dxEmitBufLoad(DxEmit *e, const V2Inst *in, uint32_t iid, uint32_t v2_bb) {
  const Inst *inst = &e->fn->c->op[in->aux0].i;
  const char *nm = inst->row->name, *rest = strchr(nm, '_');
  if (!rest) { dxFail(e, "BUF_LOAD bad name %s", nm); return; }
  rest++;
  unsigned cnt = in->aux1 & 0xffu, imm_off = instField(inst, 0, 12);
  int is_d16 = (in->aux1 & 0x100u) != 0u;
  int typed = (inst->row->enc == E_MTBUF);
  if (cnt == 0u || cnt > 4u) {
    dxFail(e, "BUF_LOAD unsupported %s cnt=%u d16=%d", nm, cnt, is_d16);
    return;
  }
  uint32_t bp_slot = e->inst_bp_slot[iid];
  uint16_t raw_uw = 0xffffu;
  uint32_t raw_off = 0u;
  if (bp_slot == 0xfffeu && e->inst_raw_uw[iid] != 0xffffu) {
    raw_uw = e->inst_raw_uw[iid];
    raw_off = e->inst_raw_off[iid];
  } else if (bp_slot == UINT32_MAX || bp_slot == 0xfffeu) {
    for (uint32_t u = 0; u < e->bp->nuses; u++) {
      const BindUse *bu = &e->bp->uses[u];
      if (bu->effect_id == iid && (bu->flags & BIND_F_STATIC) && bu->user_word != 0xffffu) {
        bp_slot = 0xfffeu;
        raw_uw = bu->user_word;
        raw_off = bu->first_byte;
        break;
      }
    }
  }
  const V2Val *av = e->fn->args + in->arg_off;
  DxVal vidx = dxGetVal(e, av[4]);
  if (is_d16) {
    dxTbTap(GPUC2_TB_D16, typed ? instField(inst, 19, 7) : GPUC2_TB_FMT_RUNTIME, cnt, 0);
    dxEmitD16(e, in, v2_bb, bp_slot, raw_uw, raw_off, vidx);
    return;
  }
  DxVal voff = dxGetVal(e, av[5]);
  DxVal soff = dxGetVal(e, av[6]);
  V2Val exec_v = (in->flags & V2_F_HAS_EXEC) ? av[in->nargs - 1u] : V2_VAL_NONE;

  // Dynamic V# fallback (or MTBUF typed): read directly through 1 GiB guest memory bands!
  if (bp_slot == UINT32_MAX || typed) {
    DxVal w[4] = { dxGetVal(e, av[0]), dxGetVal(e, av[1]), dxGetVal(e, av[2]), dxGetVal(e, av[3]) };
    if (!strncmp(rest, "load_dword", 10)) {
      dxEmitDynBufDwordLoad(e, iid, w, vidx, voff, soff, imm_off, cnt, exec_v, v2_bb, in->dst);
      return;
    }
    if (!strcmp(rest, "load_ubyte") || !strcmp(rest, "load_sbyte") || !strcmp(rest, "load_ushort") || !strcmp(rest, "load_sshort")) {
      int wide = (strstr(rest, "short") != NULL), sgn = (rest[5] == 's');
      DxBufInfo bi = dxDecodeBufDesc(e, w, vidx, voff, soff, imm_off);
      DxVal v = dxGuestSubLoad(e, bi.at64, wide, sgn, 1);
      DxVal ok = dxilCmp(e->m, DX_ICMP_ULE, dxilConstI32(e->m, wide ? 2u : 1u), bi.room);
      if (exec_v != V2_VAL_NONE && !dxExecAlways(e, exec_v, v2_bb)) ok = dxilBinop(e->m, DX_TY_I1, DX_BIN_AND, ok, dxGetVal(e, exec_v), 0u);
      e->vmap[in->dst] = dxilSelect(e->m, DX_TY_I32, ok, v, dxilConstI32(e->m, 0u));
      return;
    }
    if (!strncmp(rest, "load_format_", 12)) {
      dxTbTap(typed ? GPUC2_TB_MTBUF : GPUC2_TB_DYN, typed ? instField(inst, 19, 7) : GPUC2_TB_FMT_RUNTIME, cnt, 0);
      DxBufInfo bi = dxDecodeBufDesc(e, w, vidx, voff, soff, imm_off);
      DxVal raw[4] = { dxilConstI32(e->m, 0u), dxilConstI32(e->m, 0u), dxilConstI32(e->m, 0u), dxilConstI32(e->m, 0u) };
      DxVal parts[4];
      if (typed) {
        // The instruction's format, decoded as formats.metal g_fetch with the identity selector (emit2 passes 0xfac for
        // MTBUF): legacy modes as before; SCALED through the UINT / SINT twin; packed 32-bit layouts field by field;
        // no element (format 0 and the invalid codes) reads 0; a missing w reads 1 / 1.0f. Codes > 77 fail closed.
        uint32_t tf = instField(inst, 19, 7);
        DxFmtDesc fd;
        if (!dxFmtDescribe(tf, &fd)) { dxFail(e, "MTBUF unsupported fmt %u", tf); return; }
        DxVal c0 = dxilConstI32(e->m, 0u);
        parts[0] = parts[1] = parts[2] = parts[3] = c0;
        if (fd.legacy_mode >= 0) {
          unsigned sm = (unsigned)fd.legacy_mode;
          unsigned eb = dxTypedModeEb(sm);
          unsigned nraw = dxTypedLoadNdw(sm, cnt);
          dxGuestRawLoad(e, bi.at64, nraw, 1, raw);
          DxVal sub_idx = dxilConstI32(e->m, 0u);
          if (eb == 1u) {
            DxVal lo_b = dxilCast(e->m, DX_TY_I32, DX_CAST_TRUNC, bi.at64);
            sub_idx = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, lo_b, dxilConstI32(e->m, 3u), 0u);
          } else if (eb == 2u) {
            DxVal lo_b = dxilCast(e->m, DX_TY_I32, DX_CAST_TRUNC, bi.at64);
            sub_idx = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, lo_b, dxilConstI32(e->m, 1u), 0u), dxilConstI32(e->m, 1u), 0u);
          }
          dxUnpackTypedSpec(e, sm, cnt, sub_idx, raw, parts);
          dxScaleParts(e, fd.num, cnt < fd.nch ? cnt : fd.nch, parts);
        } else if (fd.layout != DXF_L_NONE) {
          dxGuestRawLoad(e, bi.at64, 1u, 1, raw);
          for (unsigned k = 0; k < cnt && k < fd.nch; k++) parts[k] = dxDecodeField(e, raw[0], fd.off[k], fd.bits[k], fd.num);
        }
        if (fd.layout != DXF_L_NONE && cnt == 4u && fd.nch < 4u) parts[3] = dxilConstI32(e->m, fd.w_one);
        DxVal ok = dxilBinop(e->m, DX_TY_I1, DX_BIN_OR, bi.first, dxilCmp(e->m, DX_ICMP_NE, bi.room, dxilConstI32(e->m, 0u)), 0u);
        if (exec_v != V2_VAL_NONE && !dxExecAlways(e, exec_v, v2_bb)) ok = dxilBinop(e->m, DX_TY_I1, DX_BIN_AND, ok, dxGetVal(e, exec_v), 0u);
        for (unsigned k = 0; k < cnt; k++) parts[k] = dxilSelect(e->m, DX_TY_I32, ok, parts[k], dxilConstI32(e->m, 0u));
      } else {
        (void)raw;
        DxVal oobv[4];
        dxEmitDynFormatLoad(e, w, &bi, cnt, v2_bb, parts, oobv);
        DxVal inb = dxilBinop(e->m, DX_TY_I1, DX_BIN_OR, bi.first, dxilCmp(e->m, DX_ICMP_NE, bi.room, dxilConstI32(e->m, 0u)), 0u);
        for (unsigned k = 0; k < cnt; k++) parts[k] = dxilSelect(e->m, DX_TY_I32, inb, parts[k], oobv[k]);
        if (exec_v != V2_VAL_NONE && !dxExecAlways(e, exec_v, v2_bb))
          for (unsigned k = 0; k < cnt; k++) parts[k] = dxilSelect(e->m, DX_TY_I32, dxGetVal(e, exec_v), parts[k], dxilConstI32(e->m, 0u));
      }
      dxSetMultiRes(e, in->dst, parts, (uint8_t)cnt);
      return;
    }
    dxFail(e, "BUF_LOAD dyn unsupported %s", nm);
    return;
  }

  if (!strncmp(rest, "load_format_", 12)) {
    uint32_t vc5 = 0u, vc6 = 0u;
    if (imm_off != 0u || !(dxTryConstU32(e, av[5], &vc5) && vc5 == 0u) || !(dxTryConstU32(e, av[6], &vc6) && vc6 == 0u)) {
      dxFail(e, "BUF_LOAD format nonzero offset");
      return;
    }
    uint8_t cls = e->inst_comp_cls ? e->inst_comp_cls[iid] : 0u;
    if (bp_slot < e->bp->nslots && e->slot_comp_cls) cls = e->slot_comp_cls[bp_slot];
    uint32_t ridx = dxAllocResIdxEx(e, (uint16_t)bp_slot, raw_uw, raw_off, DX_BIND_TYPED_SRV, 0u, cls);
    if (ridx == UINT32_MAX) return;
    DxVal h = dxGetResHandleEx(e, (uint16_t)bp_slot, raw_uw, raw_off, DX_BIND_TYPED_SRV, 0u, cls);
    DxVal u = dxilConstUndef(e->m, DX_TY_I32);
    DxVal c0 = dxilConstI32(e->m, 0u), c1 = dxilConstI32(e->m, 1u), c2 = dxilConstI32(e->m, 2u), c3 = dxilConstI32(e->m, 3u);
    DxVal num_rec = dxGetBufSize(e, ridx);
    DxVal inb = dxilCmp(e->m, DX_ICMP_ULT, vidx, num_rec);
    DxVal parts[4];
    uint8_t sp = e->abi->res_heap[ridx].atomic_u32;
    dxTbTap((sp >= 1u && sp <= 31u) ? GPUC2_TB_SLOT_SPEC : GPUC2_TB_SLOT_RT, GPUC2_TB_FMT_RUNTIME, cnt, 0);
    if (sp >= 1u && sp <= 31u) {
      unsigned sm = (unsigned)(sp - 1u);
      unsigned eb = dxTypedModeEb(sm);
      unsigned ndw = dxTypedLoadNdw(sm, cnt);
      DxVal boff;
      if (eb == 1u)      boff = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, vidx, dxilConstI32(e->m, ~3u), 0u);
      else if (eb == 2u) boff = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, vidx, c1, 0u), dxilConstI32(e->m, ~3u), 0u);
      else if (eb == 4u) boff = dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, vidx, c2, 0u);
      else if (eb == 8u) boff = dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, vidx, c3, 0u);
      else if (eb == 12u) boff = dxilBinop(e->m, DX_TY_I32, DX_BIN_MUL, vidx, dxilConstI32(e->m, 12u), 0u);
      else               boff = dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, vidx, dxilConstI32(e->m, 4u), 0u);
      DxVal safe_boff = dxilSelect(e->m, DX_TY_I32, inb, boff, c0);
      uint8_t lmask = (uint8_t)((1u << ndw) - 1u);
      DxVal a0[6] = { dxilConstI32(e->m, DXOP_RAW_BUF_LOAD), h, safe_boff, u, dxilConstI8(e->m, lmask), dxilConstI32(e->m, 4u) };
      DxVal res = dxilCall(e->m, DX_FN_RAW_BUF_LOAD_I32, a0, 6u);
      DxVal raw[4] = { c0, c0, c0, c0 };
      for (unsigned k = 0; k < ndw; k++) raw[k] = dxilExtract(e->m, DX_TY_I32, res, k);
      dxUnpackTypedSpec(e, sm, cnt, vidx, raw, parts);
    } else {
      DxVal mode = dxGetUserWord(e, 256u + ridx);
      DxVal is_1b  = dxModeInMask(e, mode, 0x01C00008u);
      DxVal is_2b  = dxModeInMask(e, mode, 0x3E100806u);
      DxVal is_4b  = dxModeInMask(e, mode, 0x4020F4C1u);
      DxVal is_8b  = dxModeInMask(e, mode, 0x00070310u);
      DxVal is_12b = dxModeInMask(e, mode, 0x00080000u);
      DxVal off_1b  = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, vidx, dxilConstI32(e->m, ~3u), 0u);
      DxVal off_2b  = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, vidx, c1, 0u), dxilConstI32(e->m, ~3u), 0u);
      DxVal off_4b  = dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, vidx, c2, 0u);
      DxVal off_8b  = dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, vidx, c3, 0u);
      DxVal off_12b = dxilBinop(e->m, DX_TY_I32, DX_BIN_MUL, vidx, dxilConstI32(e->m, 12u), 0u);
      DxVal off_16b = dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, vidx, dxilConstI32(e->m, 4u), 0u);
      DxVal boff = dxilSelect(e->m, DX_TY_I32, is_4b, off_4b,
                   dxilSelect(e->m, DX_TY_I32, is_8b, off_8b,
                   dxilSelect(e->m, DX_TY_I32, is_2b, off_2b,
                   dxilSelect(e->m, DX_TY_I32, is_1b, off_1b,
                   dxilSelect(e->m, DX_TY_I32, is_12b, off_12b, off_16b)))));
      DxVal safe_boff = dxilSelect(e->m, DX_TY_I32, inb, boff, c0);
      DxVal a0[6] = { dxilConstI32(e->m, DXOP_RAW_BUF_LOAD), h, safe_boff, u, dxilConstI8(e->m, 1u), dxilConstI32(e->m, 4u) };
      DxVal w0 = dxilExtract(e->m, DX_TY_I32, dxilCall(e->m, DX_FN_RAW_BUF_LOAD_I32, a0, 6u), 0u);
      DxVal w1 = c0, w2 = c0, w3 = c0;
      if (cnt >= 2u) {
        DxVal a1[6] = { dxilConstI32(e->m, DXOP_RAW_BUF_LOAD), h, dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, safe_boff, dxilConstI32(e->m, 4u), 0u), u, dxilConstI8(e->m, 1u), dxilConstI32(e->m, 4u) };
        w1 = dxilExtract(e->m, DX_TY_I32, dxilCall(e->m, DX_FN_RAW_BUF_LOAD_I32, a1, 6u), 0u);
      }
      if (cnt >= 3u) {
        DxVal a2[6] = { dxilConstI32(e->m, DXOP_RAW_BUF_LOAD), h, dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, safe_boff, dxilConstI32(e->m, 8u), 0u), u, dxilConstI8(e->m, 1u), dxilConstI32(e->m, 4u) };
        w2 = dxilExtract(e->m, DX_TY_I32, dxilCall(e->m, DX_FN_RAW_BUF_LOAD_I32, a2, 6u), 0u);
      }
      if (cnt >= 4u) {
        DxVal a3[6] = { dxilConstI32(e->m, DXOP_RAW_BUF_LOAD), h, dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, safe_boff, dxilConstI32(e->m, 12u), 0u), u, dxilConstI8(e->m, 1u), dxilConstI32(e->m, 4u) };
        w3 = dxilExtract(e->m, DX_TY_I32, dxilCall(e->m, DX_FN_RAW_BUF_LOAD_I32, a3, 6u), 0u);
      }
      dxUnpackTypedRaw(e, mode, cnt, vidx, w0, w1, w2, w3, parts);
      if (dxLean() & LEAN_FORMAT) e->blk_exit[v2_bb] = dxilCurBlock(e->m);
    }
    for (unsigned k = 0; k < cnt; k++) parts[k] = dxilSelect(e->m, DX_TY_I32, inb, parts[k], c0);
    dxSetMultiRes(e, in->dst, parts, (uint8_t)cnt);
    return;
  }
  if (!strncmp(rest, "load_dword", 10) || !strcmp(rest, "load_ubyte") || !strcmp(rest, "load_sbyte") ||
      !strcmp(rest, "load_ushort") || !strcmp(rest, "load_sshort")) {
    uint8_t uflags = dxBufUavFlags(e, bp_slot, raw_uw, raw_off);
    uint8_t bkind = (uflags != 0u) ? DX_BIND_RAW_UAV : DX_BIND_RAW_SRV;
    uint32_t ridx = dxAllocResIdxEx(e, (uint16_t)bp_slot, raw_uw, raw_off, bkind, 0u, 0u);
    if (ridx == UINT32_MAX) return;
    DxVal h = dxGetResHandleEx(e, (uint16_t)bp_slot, raw_uw, raw_off, bkind, 0u, 0u);
    DxVal off = dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, voff, soff, 0u);
    if (imm_off) off = dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, off, dxilConstI32(e->m, imm_off), 0u);
    uint32_t vc = 0u;
    if (!(dxTryConstU32(e, av[4], &vc) && vc == 0u)) {
      DxVal stride = (bp_slot < e->bp->nslots) ? dxGetUserWord(e, 128u + bp_slot) : dxGetUserWord(e, 256u + ridx);
      off = dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, off, dxilBinop(e->m, DX_TY_I32, DX_BIN_MUL, vidx, stride, 0u), 0u);
    }
    if (!strncmp(rest, "load_dword", 10)) {
      if (uflags & 2u) {
        V2Val ev = (in->flags & V2_F_HAS_EXEC) ? av[in->nargs - 1u] : V2_VAL_NONE;
        dxEmitCoherentRawBufLoad(e, ridx, h, off, cnt, ev, in->dst, v2_bb);
        return;
      }
      DxVal parts[4];
      uint32_t static_off = 0u, min_b = dxMinBufBytes(e, ridx);
      if (min_b > 0u && dxTryStaticBufOff(e, av[4], av[5], av[6], imm_off, &static_off) &&
          (uint64_t)static_off + (uint64_t)cnt * 4ull <= (uint64_t)min_b) {
        uint8_t mask = (uint8_t)((1u << cnt) - 1u);
        DxVal a[6] = {
          dxilConstI32(e->m, DXOP_RAW_BUF_LOAD), h, dxilConstI32(e->m, static_off),
          dxilConstUndef(e->m, DX_TY_I32), dxilConstI8(e->m, mask), dxilConstI32(e->m, 4u)
        };
        DxVal res = dxilCall(e->m, DX_FN_RAW_BUF_LOAD_I32, a, 6u);
        for (unsigned k = 0; k < cnt; k++) parts[k] = dxilExtract(e->m, DX_TY_I32, res, k);
        dxCommitMinBytes(e, ridx, (uint32_t)((uint64_t)static_off + (uint64_t)cnt * 4ull));
      } else {
        dxEmitRawBufLoadGuarded(e, ridx, h, off, cnt, parts);
      }
      dxSetMultiRes(e, in->dst, parts, (uint8_t)cnt);
    } else {
      int wide = (strstr(rest, "short") != NULL), sgn = (rest[5] == 's');
      uint32_t static_off = 0u, min_b = dxMinBufBytes(e, ridx);
      uint64_t end64 = 0ull;
      int elide = 0;
      if (min_b > 0u && dxTryStaticBufOff(e, av[4], av[5], av[6], imm_off, &static_off)) {
        uint64_t acc_end = (uint64_t)static_off + (wide ? 2ull : 1ull);
        uint64_t dw_end  = (uint64_t)(static_off & ~3u) + 4ull;
        end64 = acc_end > dw_end ? acc_end : dw_end;
        if (end64 <= (uint64_t)min_b && end64 <= 0x7fffff00ull) elide = 1;
      }
      if (elide) {
        DxVal a[6] = { dxilConstI32(e->m, DXOP_RAW_BUF_LOAD), h, dxilConstI32(e->m, static_off & ~3u),
                       dxilConstUndef(e->m, DX_TY_I32), dxilConstI8(e->m, 1u), dxilConstI32(e->m, 4u) };
        DxVal w0 = dxilExtract(e->m, DX_TY_I32, dxilCall(e->m, DX_FN_RAW_BUF_LOAD_I32, a, 6u), 0u);
        uint32_t sh_amt = (static_off & (wide ? 2u : 3u)) << 3;
        DxVal x = sh_amt ? dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, w0, dxilConstI32(e->m, sh_amt), 0u) : w0;
        e->vmap[in->dst] = sgn ? (wide ? dxSext16(e, x) : dxSext8(e, x))
                               : dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, x, dxilConstI32(e->m, wide ? 0xffffu : 0xffu), 0u);
        dxCommitMinBytes(e, ridx, (uint32_t)end64);
      } else {
        DxVal buf_bytes = dxGetBufSize(e, ridx);
        DxVal c0 = dxilConstI32(e->m, 0u);
        const int lean = (dxLean() & LEAN_RANGE) != 0u;
        DxVal off_ok = lean ? DX_VAL_NONE : dxilCmp(e->m, DX_ICMP_ULT, off, buf_bytes);
        DxVal rem = lean ? DX_VAL_NONE : dxilBinop(e->m, DX_TY_I32, DX_BIN_SUB, buf_bytes, off, 0u);
        DxVal inb = lean ? dxInRange(e, ridx, off, wide ? 2u : 1u) : dxilBinop(e->m, DX_TY_I1, DX_BIN_AND, off_ok,
                              dxilCmp(e->m, DX_ICMP_UGE, rem, dxilConstI32(e->m, wide ? 2u : 1u)), 0u);
        DxVal boff_a = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, off, dxilConstI32(e->m, ~3u), 0u);
        DxVal safe_boff = dxilSelect(e->m, DX_TY_I32, inb, boff_a, c0);
        DxVal a[6] = { dxilConstI32(e->m, DXOP_RAW_BUF_LOAD), h, safe_boff, dxilConstUndef(e->m, DX_TY_I32), dxilConstI8(e->m, 1u), dxilConstI32(e->m, 4u) };
        DxVal w0 = dxilExtract(e->m, DX_TY_I32, dxilCall(e->m, DX_FN_RAW_BUF_LOAD_I32, a, 6u), 0u);
        DxVal sh = dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, off, dxilConstI32(e->m, wide ? 2u : 3u), 0u), dxilConstI32(e->m, 3u), 0u);
        DxVal x = dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, w0, sh, 0u);
        DxVal val = sgn ? (wide ? dxSext16(e, x) : dxSext8(e, x))
                        : dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, x, dxilConstI32(e->m, wide ? 0xffffu : 0xffu), 0u);
        e->vmap[in->dst] = dxilSelect(e->m, DX_TY_I32, inb, val, c0);
      }
    }
    return;
  }
  dxFail(e, "BUF_LOAD unsupported op %s", nm);
}

static int dxIsRodataHiRec(const V2Func *fn, V2Val v, V2Val *vis, uint32_t *nvis, int depth) {
  if (depth > 16 || v >= fn->nval) return 0;
  for (uint32_t i = 0; i < *nvis; i++) if (vis[i] == v) return 2; // cycle back-edge (neutral)
  if (*nvis >= 64u) return 0;
  vis[(*nvis)++] = v;
  uint32_t di = fn->def_inst[v];
  if (di >= fn->ninst) return 0;
  const V2Inst *in = &fn->insts[di];
  if (in->kind == V2_OP_CONST) return ((uint32_t)in->imm64 == 0xc500u) ? 1 : 0;
  if (in->kind == V2_OP_COPY || in->kind == V2_OP_BITCAST ||
      in->kind == V2_OP_READFIRSTLANE || in->kind == V2_OP_READLANE) {
    return (in->nargs >= 1u) ? dxIsRodataHiRec(fn, fn->args[in->arg_off], vis, nvis, depth + 1) : 0;
  }
  if (in->kind == V2_OP_PSEL && in->nargs >= 2u) {
    return dxIsRodataHiRec(fn, fn->args[in->arg_off + 1u], vis, nvis, depth + 1);
  }
  if (in->kind == V2_OP_SELECT && in->nargs >= 3u) {
    int r1 = dxIsRodataHiRec(fn, fn->args[in->arg_off + 1u], vis, nvis, depth + 1);
    int r2 = dxIsRodataHiRec(fn, fn->args[in->arg_off + 2u], vis, nvis, depth + 1);
    if (!r1 || !r2) return 0;
    return (r1 == 1 || r2 == 1) ? 1 : 2;
  }
  if (in->kind == V2_OP_PHI && in->nargs >= 1u) {
    int any_yes = 0;
    for (uint32_t k = 0; k < in->nargs; k++) {
      int r = dxIsRodataHiRec(fn, fn->args[in->arg_off + k], vis, nvis, depth + 1);
      if (r == 0) return 0;
      if (r == 1) any_yes = 1;
    }
    return any_yes ? 1 : 2;
  }
  if (in->kind == V2_OP_CARRY_ADD && in->nargs >= 2u) {
    int r0 = dxIsRodataHiRec(fn, fn->args[in->arg_off], vis, nvis, depth + 1);
    if (r0 == 1) return 1;
    int r1 = dxIsRodataHiRec(fn, fn->args[in->arg_off + 1u], vis, nvis, depth + 1);
    return (r1 == 1) ? 1 : (r0 == 2 || r1 == 2 ? 2 : 0);
  }
  if (in->kind == V2_OP_EXTRACT_HI && in->nargs >= 1u) {
    V2Val p = fn->args[in->arg_off];
    if (p < fn->nval && fn->def_inst[p] < fn->ninst) {
      const V2Inst *pi = &fn->insts[fn->def_inst[p]];
      if (pi->kind == V2_OP_PACK2 && pi->nargs >= 2u) return dxIsRodataHiRec(fn, fn->args[pi->arg_off + 1u], vis, nvis, depth + 1);
      if (pi->kind == V2_OP_CONST) return (((pi->imm64 >> 32) & 0xffffffffull) == 0xc500ull) ? 1 : 0;
    }
    return 0;
  }
  if (in->kind == V2_OP_VALU && in->aux0 < (uint32_t)V2_NVECTOR_ROWS) {
    const char *nm = v2VectorRows[in->aux0].name;
    if (!strcmp(nm, "v_mov_b32") && in->nargs >= 1u) return dxIsRodataHiRec(fn, fn->args[in->arg_off], vis, nvis, depth + 1);
    if (!strcmp(nm, "v_add_nc_u32") && in->nargs >= 2u) {
      int r0 = dxIsRodataHiRec(fn, fn->args[in->arg_off], vis, nvis, depth + 1);
      if (r0 == 1) return 1;
      int r1 = dxIsRodataHiRec(fn, fn->args[in->arg_off + 1u], vis, nvis, depth + 1);
      return (r1 == 1) ? 1 : (r0 == 2 || r1 == 2 ? 2 : 0);
    }
  }
  if (in->kind == V2_OP_SALU && in->aux0 < (uint32_t)V2_NSCALAR_ROWS) {
    const char *nm = v2ScalarRows[in->aux0].name;
    if ((!strcmp(nm, "s_add_u32") || !strcmp(nm, "s_addc_u32") || !strcmp(nm, "s_add_i32")) && in->nargs >= 2u) {
      int r0 = dxIsRodataHiRec(fn, fn->args[in->arg_off], vis, nvis, depth + 1);
      if (r0 == 1) return 1;
      int r1 = dxIsRodataHiRec(fn, fn->args[in->arg_off + 1u], vis, nvis, depth + 1);
      return (r1 == 1) ? 1 : (r0 == 2 || r1 == 2 ? 2 : 0);
    }
  }
  return 0;
}

static int dxIsRodataHi(const V2Func *fn, V2Val v, int depth) {
  (void)depth;
  V2Val vis[64];
  uint32_t nvis = 0u;
  return dxIsRodataHiRec(fn, v, vis, &nvis, 0) == 1;
}

static int dxEnsureRodata(DxEmit *e) {
  if (e->ro_inited) return 1;
  const gpuProgram *p = e->fn->c->p;
  const uint32_t front = (dxLean() & LEAN_TABLE) ? DX_FT_WORDS : 0u;
  if (!p->code || p->words == 0u || p->words > 262144u) {
    dxFail(e, "rodata too large (%u words)", p->words);
    return 0;
  }
  uint32_t *both = front ? (uint32_t *)malloc((size_t)(front + p->words) * sizeof *both) : NULL;
  if (both) { dxFmtTable(both); memcpy(both + front, p->code, (size_t)p->words * sizeof *both); }
  const int bad = (front && !both) || dxilSetRodata(e->m, both ? both : p->code, front + p->words) != 0;
  free(both);
  if (bad) {
    dxFail(e, "dxilSetRodata oom");
    return 0;
  }
  e->ro_nwords = p->words;
  e->ro_inited = 1;
  return 1;
}

static DxVal dxLoadRodataWordDyn(DxEmit *e, DxVal widx) {
  DxVal lim = dxilConstI32(e->m, e->ro_nwords);
  DxVal inb = dxilCmp(e->m, DX_ICMP_ULT, widx, lim);
  DxVal safe = dxilSelect(e->m, DX_TY_I32, inb, widx, dxilConstI32(e->m, 0u));
  if (dxLean() & LEAN_TABLE) safe = dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, safe, dxilConstI32(e->m, DX_FT_WORDS), 0u);
  DxVal v = dxilRodataLoad(e->m, safe);
  return dxilSelect(e->m, DX_TY_I32, inb, v, dxilConstI32(e->m, 0u));
}

static void dxEmitSmemLoad(DxEmit *e, const V2Inst *in, uint32_t v2_bb) {
  const V2Func *fn = e->fn;
  const gpuProgram *p = fn->c->p;
  unsigned cnt = in->aux0 & 0xffu;
  int is_buf = (in->aux0 & 0x100u) != 0u;
  if (cnt == 0u || cnt > 16u || in->nargs < (is_buf ? 4u : 2u)) {
    dxFail(e, "SMEM_LOAD bad is_buf=%d cnt=%u", is_buf, cnt);
    return;
  }
  const V2Val *av = fn->args + in->arg_off;
  int has_exec = (in->flags & V2_F_HAS_EXEC) != 0u && in->nargs > (is_buf ? 5u : 3u);
  int guard_exec = has_exec && !dxExecAlways(e, av[in->nargs - 1u], v2_bb);
  uint32_t pre_bb = dxilCurBlock(e->m), ld_bb = pre_bb, cont_bb = pre_bb;
  if (guard_exec) {
    ld_bb = dxilAddBlock(e->m);
    cont_bb = dxilAddBlock(e->m);
    dxilCondBr(e->m, dxGetVal(e, av[in->nargs - 1u]), ld_bb, cont_bb);
    dxilSetBlock(e->m, ld_bb);
  }
  DxVal parts[16];
  if (is_buf) {
    dxilAddSfi0(e->m, DX_SFI_INT64_OPS);
    DxVal w[4] = { dxGetVal(e, av[0]), dxGetVal(e, av[1]), dxGetVal(e, av[2]), dxGetVal(e, av[3]) };
    DxVal hi16 = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, w[1], dxilConstI32(e->m, 0xffffu), 0u);
    DxVal base64 = dxilBinop(e->m, DX_TY_I64, DX_BIN_OR, dxilCast(e->m, DX_TY_I64, DX_CAST_ZEXT, w[0]),
                             dxilBinop(e->m, DX_TY_I64, DX_BIN_SHL, dxilCast(e->m, DX_TY_I64, DX_CAST_ZEXT, hi16), dxilConstI64(e->m, 32ull), 0u), 0u);
    DxVal stride = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, w[1], dxilConstI32(e->m, 16u), 0u), dxilConstI32(e->m, 0x3fffu), 0u);
    DxVal w2_64 = dxilCast(e->m, DX_TY_I64, DX_CAST_ZEXT, w[2]);
    DxVal tot64 = dxilSelect(e->m, DX_TY_I64, dxilCmp(e->m, DX_ICMP_NE, stride, dxilConstI32(e->m, 0u)),
                             dxilBinop(e->m, DX_TY_I64, DX_BIN_MUL, dxilCast(e->m, DX_TY_I64, DX_CAST_ZEXT, stride), w2_64, 0u), w2_64);
    int has_dyn = (in->aux1 == 0u && in->nargs >= 5u);
    DxVal rel32 = has_dyn ? dxGetVal(e, av[4]) : dxilConstI32(e->m, 0u);
    if ((uint32_t)in->imm64 != 0u) rel32 = dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, rel32, dxilConstI32(e->m, (uint32_t)in->imm64), 0u);
    rel32 = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, rel32, dxilConstI32(e->m, ~3u), 0u);
    DxVal rel64 = dxilCast(e->m, DX_TY_I64, DX_CAST_ZEXT, rel32);
    DxVal ea64 = dxilBinop(e->m, DX_TY_I64, DX_BIN_ADD, base64, rel64, 0u);
    int nu = in->uni < V2_UNI_SIMD32;
    if (!has_dyn && (in->imm64 & 3ull) == 0ull && in->imm64 <= 4095ull) {
      DxVal h = DX_VAL_NONE, boff = DX_VAL_NONE;
      dxGuestBandResolveCached(e, dxCanonV2(fn, av[0]), dxCanonV2(fn, av[1]), V2_VAL_NONE,
                               (int32_t)in->imm64, 0, nu, 0, ea64, &h, &boff, NULL);
      dxGuestRawLoadAt(e, h, boff, ea64, cnt, parts);
    } else {
      dxGuestRawLoad(e, ea64, cnt, nu, parts);
    }
    DxVal c0 = dxilConstI32(e->m, 0u);
    for (unsigned k = 0; k < cnt; k++) {
      DxVal end64 = dxilBinop(e->m, DX_TY_I64, DX_BIN_ADD, rel64, dxilConstI64(e->m, (uint64_t)(k + 1u) * 4ull), 0u);
      parts[k] = dxilSelect(e->m, DX_TY_I32, dxilCmp(e->m, DX_ICMP_ULE, end64, tot64), parts[k], c0);
    }
  } else {
    int has_dyn = (in->aux1 == 0u && in->nargs >= 3u);
    if (!dxIsRodataHi(fn, av[1], 0)) {
      dxilAddSfi0(e->m, DX_SFI_INT64_OPS);
      int nu = in->uni < V2_UNI_SIMD32;
      if ((in->flags & V2_F_RAW_DESC) && !(in->flags & V2_F_COHERENT)) {
        // Match emit2.c v2_xlate_d32((a[0] + a[2] + (uint)off) & ~3u, env): 32-bit wrap!
        DxVal lo_base = dxGetVal(e, av[0]);
        if (has_dyn) lo_base = dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, lo_base, dxGetVal(e, av[2]), 0u);
        DxVal lo32 = ((uint32_t)in->imm64 != 0u)
                     ? dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, lo_base, dxilConstI32(e->m, (uint32_t)in->imm64), 0u)
                     : lo_base;
        lo32 = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, lo32, dxilConstI32(e->m, ~3u), 0u);
        DxVal ea_actual = dxilCast(e->m, DX_TY_I64, DX_CAST_ZEXT, lo32);
        if ((in->imm64 & 3ull) == 0ull && in->imm64 <= 4095ull) {
          DxVal h = DX_VAL_NONE, boff = DX_VAL_NONE;
          dxGuestBandResolveCached(e, dxCanonV2(fn, av[0]), V2_VAL_NONE, has_dyn ? dxCanonV2(fn, av[2]) : V2_VAL_NONE,
                                   (int32_t)in->imm64, 0, nu, 1, ea_actual, &h, &boff, NULL);
          dxGuestRawLoadAt(e, h, boff, ea_actual, cnt, parts);
        } else {
          DxVal h = DX_VAL_NONE, boff = DX_VAL_NONE;
          dxGuestBandHandleEx(e, ea_actual, 0, nu, 1, &h, &boff, NULL);
          dxGuestRawLoadAt(e, h, boff, ea_actual, cnt, parts);
        }
      } else {
        DxVal ea_base = dxilBinop(e->m, DX_TY_I64, DX_BIN_OR, dxilCast(e->m, DX_TY_I64, DX_CAST_ZEXT, dxGetVal(e, av[0])),
                                  dxilBinop(e->m, DX_TY_I64, DX_BIN_SHL, dxilCast(e->m, DX_TY_I64, DX_CAST_ZEXT, dxGetVal(e, av[1])), dxilConstI64(e->m, 32ull), 0u), 0u);
        if (has_dyn) ea_base = dxilBinop(e->m, DX_TY_I64, DX_BIN_ADD, ea_base, dxilCast(e->m, DX_TY_I64, DX_CAST_ZEXT, dxGetVal(e, av[2])), 0u);
        DxVal ea_actual = (in->imm64 != 0ull) ? dxilBinop(e->m, DX_TY_I64, DX_BIN_ADD, ea_base, dxilConstI64(e->m, in->imm64), 0u) : ea_base;
        if (in->imm64 <= 4095ull) {
          DxVal h = DX_VAL_NONE, boff = DX_VAL_NONE;
          dxGuestBandResolveCached(e, dxCanonV2(fn, av[0]), dxCanonV2(fn, av[1]), has_dyn ? dxCanonV2(fn, av[2]) : V2_VAL_NONE,
                                   (int32_t)in->imm64, 0, nu, 0, ea_actual, &h, &boff, NULL);
          dxGuestRawLoadAt(e, h, boff, ea_actual, cnt, parts);
        } else {
          dxGuestRawLoad(e, ea_actual, cnt, nu, parts);
        }
      }
    } else {
      uint32_t base_c = 0u, off_c = 0u;
      int all_const = dxTryConstU32(e, av[0], &base_c) && (!has_dyn || dxTryConstU32(e, av[2], &off_c));
      if (all_const) {
        uint32_t byte_off = (base_c + (has_dyn ? off_c : 0u) + (uint32_t)in->imm64) & ~3u;
        uint32_t w0 = byte_off >> 2;
        for (unsigned k = 0; k < cnt; k++) {
          uint32_t w = (w0 + k < p->words) ? p->code[w0 + k] : 0u;
          parts[k] = dxilConstI32(e->m, w);
        }
      } else {
        if (!dxEnsureRodata(e)) return;
        DxVal boff = dxGetVal(e, av[0]);
        if (has_dyn) boff = dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, boff, dxGetVal(e, av[2]), 0u);
        if ((uint32_t)in->imm64 != 0u) boff = dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, boff, dxilConstI32(e->m, (uint32_t)in->imm64), 0u);
        DxVal w0 = dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, boff, dxilConstI32(e->m, 2u), 0u);
        for (unsigned k = 0; k < cnt; k++) {
          DxVal wi = k ? dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, w0, dxilConstI32(e->m, k), 0u) : w0;
          parts[k] = dxLoadRodataWordDyn(e, wi);
        }
      }
    }
  }
  if (guard_exec) {
    dxilBr(e->m, cont_bb);
    dxilSetBlock(e->m, cont_bb);
    e->blk_exit[v2_bb] = cont_bb;
    DxVal z32 = dxilConstI32(e->m, 0u);
    for (unsigned k = 0; k < cnt; k++) {
      DxVal phi = dxilPhi(e->m, DX_TY_I32);
      dxilPhiAdd(e->m, phi, z32, pre_bb);
      dxilPhiAdd(e->m, phi, parts[k], ld_bb);
      parts[k] = phi;
    }
  }
  dxSetMultiRes(e, in->dst, parts, (uint8_t)cnt);
}

static void dxEmitWbLoad(DxEmit *e, const V2Inst *in) {
  const V2Func *fn = e->fn;
  const gpuProgram *p = fn->c->p;
  unsigned cnt = in->aux0 & 0xffu;
  if (cnt == 0u || cnt > 16u || in->nargs < 1u) { dxFail(e, "WB_LOAD bad"); return; }
  const V2Val *av = fn->args + in->arg_off;
  if (av[0] >= fn->nval) { dxFail(e, "WB_LOAD bad val"); return; }
  int has_dyn = (in->aux1 == 0u && in->nargs >= 2u);
  DxVal parts[16];
  if (!e->v_is_rodata_wb[av[0]]) {
    if (e->v_wb_lo[av[0]] == DX_VAL_NONE || e->v_wb_hi[av[0]] == DX_VAL_NONE) {
      dxFail(e, "WB_LOAD missing dyn base");
      return;
    }
    dxilAddSfi0(e->m, DX_SFI_INT64_OPS);
    DxVal ea_base = dxilBinop(e->m, DX_TY_I64, DX_BIN_OR, dxilCast(e->m, DX_TY_I64, DX_CAST_ZEXT, e->v_wb_lo[av[0]]),
                              dxilBinop(e->m, DX_TY_I64, DX_BIN_SHL, dxilCast(e->m, DX_TY_I64, DX_CAST_ZEXT, e->v_wb_hi[av[0]]), dxilConstI64(e->m, 32ull), 0u), 0u);
    if (has_dyn) ea_base = dxilBinop(e->m, DX_TY_I64, DX_BIN_ADD, ea_base, dxilCast(e->m, DX_TY_I64, DX_CAST_ZEXT, dxGetVal(e, av[1])), 0u);
    DxVal ea_actual = (in->imm64 != 0ull) ? dxilBinop(e->m, DX_TY_I64, DX_BIN_ADD, ea_base, dxilConstI64(e->m, in->imm64), 0u) : ea_base;
    int nu = in->uni < V2_UNI_SIMD32;
    if (in->imm64 <= 4095ull) {
      DxVal h = DX_VAL_NONE, boff = DX_VAL_NONE;
      dxGuestBandResolveCached(e, dxCanonV2(fn, av[0]), V2_VAL_NONE, has_dyn ? dxCanonV2(fn, av[1]) : V2_VAL_NONE,
                               (int32_t)in->imm64, 0, nu, 2u, ea_actual, &h, &boff, NULL);
      dxGuestRawLoadAt(e, h, boff, ea_actual, cnt, parts);
    } else {
      dxGuestRawLoad(e, ea_actual, cnt, nu, parts);
    }
    dxSetMultiRes(e, in->dst, parts, (uint8_t)cnt);
    return;
  }
  uint32_t base_c = 0u, off_c = 0u;
  V2Val wb_lo = V2_VAL_NONE;
  uint32_t wb_di = fn->def_inst[av[0]];
  if (wb_di < fn->ninst && fn->insts[wb_di].kind == V2_OP_LOAD_WB) wb_lo = fn->args[fn->insts[wb_di].arg_off];
  int all_const = (wb_lo != V2_VAL_NONE && dxTryConstU32(e, wb_lo, &base_c)) && (!has_dyn || dxTryConstU32(e, av[1], &off_c));
  if (all_const) {
    uint32_t byte_off = (base_c + (has_dyn ? off_c : 0u) + (uint32_t)in->imm64) & ~3u;
    uint32_t w0 = byte_off >> 2;
    for (unsigned k = 0; k < cnt; k++) {
      uint32_t w = (w0 + k < p->words) ? p->code[w0 + k] : 0u;
      parts[k] = dxilConstI32(e->m, w);
    }
  } else {
    if (!dxEnsureRodata(e)) return;
    DxVal boff = dxGetVal(e, av[0]);
    if (has_dyn) boff = dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, boff, dxGetVal(e, av[1]), 0u);
    if ((uint32_t)in->imm64 != 0u) boff = dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, boff, dxilConstI32(e->m, (uint32_t)in->imm64), 0u);
    DxVal w0 = dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, boff, dxilConstI32(e->m, 2u), 0u);
    for (unsigned k = 0; k < cnt; k++) {
      DxVal wi = k ? dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, w0, dxilConstI32(e->m, k), 0u) : w0;
      parts[k] = dxLoadRodataWordDyn(e, wi);
    }
  }
  dxSetMultiRes(e, in->dst, parts, (uint8_t)cnt);
}

static int dxGlobalAddrIsRodata(const V2Func *fn, V2Val a0) {
  if (a0 >= fn->nval || fn->def_inst[a0] >= fn->ninst) return 0;
  const V2Inst *di = &fn->insts[fn->def_inst[a0]];
  if (di->kind == V2_OP_PACK2 && dxIsRodataHi(fn, fn->args[di->arg_off + 1u], 0)) return 1;
  if (di->kind == V2_OP_CONST && ((di->imm64 >> 40) & 0xffull) == 0xc5ull) return 1;
  return 0;
}

static DxVal dxGlobalBuildBase64(DxEmit *e, const V2Inst *in) {
  dxilAddSfi0(e->m, DX_SFI_INT64_OPS);
  int has_saddr = (in->aux1 & 0x100u) != 0u;
  const V2Val *av = e->fn->args + in->arg_off;
  DxVal ea = dxGetVal(e, av[0]);
  if (has_saddr) ea = dxilBinop(e->m, DX_TY_I64, DX_BIN_ADD, ea, dxilCast(e->m, DX_TY_I64, DX_CAST_ZEXT, dxGetVal(e, av[1])), 0u);
  return ea;
}

static DxVal dxGlobalBuildEa64(DxEmit *e, const V2Inst *in) {
  const Inst *inst = &e->fn->c->op[in->aux0].i;
  int32_t off = (int32_t)(instField(inst, 0, 12) << 20) >> 20;
  DxVal ea = dxGlobalBuildBase64(e, in);
  if (off != 0) ea = dxilBinop(e->m, DX_TY_I64, DX_BIN_ADD, ea, dxilConstI64(e->m, (uint64_t)(int64_t)off), 0u);
  return ea;
}

static void dxEmitGlobalLoad(DxEmit *e, const V2Inst *in, uint32_t v2_bb) {
  const V2Func *fn = e->fn;
  const Inst *inst = &fn->c->op[in->aux0].i;
  const char *nm = inst->row->name, *rest = nm + 7;
  unsigned cnt = in->aux1 & 0xffu;
  int has_saddr = (in->aux1 & 0x100u) != 0u;
  int32_t off = (int32_t)(instField(inst, 0, 12) << 20) >> 20;
  const V2Val *av = fn->args + in->arg_off;
  V2Val exec_v = av[in->nargs - 1u];
  int ex_ok = dxExecAlways(e, exec_v, v2_bb);
  DxVal ev = ex_ok ? DX_VAL_NONE : dxGetVal(e, exec_v);

  if (dxGlobalAddrIsRodata(fn, av[0])) {
    const V2Inst *di = &fn->insts[fn->def_inst[av[0]]];
    DxVal lo32 = (di->kind == V2_OP_PACK2) ? dxGetVal(e, fn->args[di->arg_off]) : dxilConstI32(e->m, (uint32_t)di->imm64);
    if (!dxEnsureRodata(e)) return;
    DxVal boff = lo32;
    if (has_saddr) boff = dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, boff, dxGetVal(e, av[1]), 0u);
    if (off != 0)  boff = dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, boff, dxilConstI32(e->m, (uint32_t)off), 0u);
    DxVal w0 = dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, boff, dxilConstI32(e->m, 2u), 0u);
    if (!strncmp(rest, "load_dword", 10) && cnt >= 1u && cnt <= 4u) {
      DxVal parts[4];
      for (unsigned k = 0; k < cnt; k++) {
        DxVal wi = k ? dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, w0, dxilConstI32(e->m, k), 0u) : w0;
        parts[k] = dxLoadRodataWordDyn(e, wi);
      }
      dxSetMultiRes(e, in->dst, parts, (uint8_t)cnt);
      return;
    }
    if (!strcmp(rest, "load_ubyte") || !strcmp(rest, "load_sbyte") || !strcmp(rest, "load_ushort") || !strcmp(rest, "load_sshort")) {
      int wide = (strstr(rest, "short") != NULL), sgn = (rest[5] == 's');
      DxVal word = dxLoadRodataWordDyn(e, w0);
      DxVal sh = dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, boff, dxilConstI32(e->m, wide ? 2u : 3u), 0u), dxilConstI32(e->m, 3u), 0u);
      DxVal x = dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, word, sh, 0u);
      e->vmap[in->dst] = sgn ? (wide ? dxSext16(e, x) : dxSext8(e, x))
                             : dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, x, dxilConstI32(e->m, wide ? 0xffffu : 0xffu), 0u);
      return;
    }
    dxFail(e, "GLOBAL_LOAD rodata unsupported %s", nm);
    return;
  }

  DxVal ea_base = dxGlobalBuildBase64(e, in);
  DxVal ea = (off != 0) ? dxilBinop(e->m, DX_TY_I64, DX_BIN_ADD, ea_base, dxilConstI64(e->m, (uint64_t)(int64_t)off), 0u) : ea_base;
  V2Val k_lo = V2_VAL_NONE, k_hi = V2_VAL_NONE;
  dxUnpackBase64Key(fn, av[0], &k_lo, &k_hi);
  V2Val k_dyn = has_saddr ? dxCanonV2(fn, av[1]) : V2_VAL_NONE;
  if (!strncmp(rest, "load_dword", 10) && cnt >= 1u && cnt <= 4u) {
    if (e->has_glob_atomic && cnt == 1u) {
      dxGuestCoherentLoad1(e, ea, exec_v, DX_VAL_NONE, in->dst, v2_bb);
      return;
    }
    DxVal h = DX_VAL_NONE, boff = DX_VAL_NONE, parts[4];
    dxGuestBandResolveCached(e, k_lo, k_hi, k_dyn, off, 0, 1, 0, ea, &h, &boff, NULL);
    dxGuestRawLoadAt(e, h, boff, ea, cnt, parts);
    if (!ex_ok) {
      DxVal c0 = dxilConstI32(e->m, 0u);
      for (unsigned k = 0; k < cnt; k++) parts[k] = dxilSelect(e->m, DX_TY_I32, ev, parts[k], c0);
    }
    dxSetMultiRes(e, in->dst, parts, (uint8_t)cnt);
    return;
  }
  if (!strcmp(rest, "load_ubyte") || !strcmp(rest, "load_sbyte") || !strcmp(rest, "load_ushort") || !strcmp(rest, "load_sshort")) {
    int wide = (strstr(rest, "short") != NULL), sgn = (rest[5] == 's');
    DxVal h = DX_VAL_NONE, boff = DX_VAL_NONE;
    dxGuestBandResolveCached(e, k_lo, k_hi, k_dyn, off, 0, 1, 0, ea, &h, &boff, NULL);
    DxVal x = dxGuestSubLoadAt(e, h, boff, ea, wide, sgn);
    e->vmap[in->dst] = ex_ok ? x : dxilSelect(e->m, DX_TY_I32, ev, x, dxilConstI32(e->m, 0u));
    return;
  }
  dxFail(e, "GLOBAL_LOAD unsupported %s", nm);
}

static void dxEmitGlobalStore(DxEmit *e, const V2Inst *in, uint32_t v2_bb) {
  const Inst *inst = &e->fn->c->op[in->aux0].i;
  const char *nm = inst->row->name, *rest = nm + 7;
  unsigned cnt = in->aux1 & 0xffu;
  int has_saddr = (in->aux1 & 0x100u) != 0u;
  int32_t off = (int32_t)(instField(inst, 0, 12) << 20) >> 20;
  const V2Val *av = e->fn->args + in->arg_off;
  V2Val exec_v = av[in->nargs - 1u];
  DxVal ea_base = dxGlobalBuildBase64(e, in);
  DxVal ea = (off != 0) ? dxilBinop(e->m, DX_TY_I64, DX_BIN_ADD, ea_base, dxilConstI64(e->m, (uint64_t)(int64_t)off), 0u) : ea_base;
  V2Val k_lo = V2_VAL_NONE, k_hi = V2_VAL_NONE;
  dxUnpackBase64Key(e->fn, av[0], &k_lo, &k_hi);
  V2Val k_dyn = has_saddr ? dxCanonV2(e->fn, av[1]) : V2_VAL_NONE;
  if (!strncmp(rest, "store_dword", 11) && cnt >= 1u && cnt <= 4u) {
    DxVal dv[4], h = DX_VAL_NONE, boff = DX_VAL_NONE, in_ap = DX_VAL_NONE;
    for (unsigned k = 0; k < cnt; k++) dv[k] = dxGetVal(e, av[2u + k]);
    dxGuestBandResolveCached(e, k_lo, k_hi, k_dyn, off, 1, 1, 0, ea, &h, &boff, &in_ap);
    dxGuestRawStoreAt(e, h, boff, in_ap, dv, cnt, exec_v, DX_VAL_NONE, v2_bb);
    return;
  }
  if (!strcmp(rest, "store_byte") || !strcmp(rest, "store_short")) {
    DxVal h = DX_VAL_NONE, boff = DX_VAL_NONE, in_ap = DX_VAL_NONE;
    dxGuestBandResolveCached(e, k_lo, k_hi, k_dyn, off, 1, 1, 0, ea, &h, &boff, &in_ap);
    dxGuestSubStoreAt(e, h, boff, in_ap, dxGetVal(e, av[2]), !strcmp(rest, "store_short"), exec_v, DX_VAL_NONE, v2_bb);
    return;
  }
  dxFail(e, "GLOBAL_STORE unsupported %s", nm);
}

static void dxEmitGlobalAtomic(DxEmit *e, const V2Inst *in, uint32_t v2_bb) {
  const Inst *inst = &e->fn->c->op[in->aux0].i;
  const char *nm = inst->row->name, *rest = nm + 7;
  if (strncmp(rest, "atomic_", 7) != 0) { dxFail(e, "GLOBAL_ATOMIC bad %s", nm); return; }
  uint32_t dx_aop = UINT32_MAX; int is_cas = 0, is_sub = 0;
  if (!dxMapAtomicOp(rest + 7, &dx_aop, &is_cas, &is_sub)) { dxFail(e, "GLOBAL_ATOMIC unsupported %s", nm); return; }
  const V2Val *av = e->fn->args + in->arg_off;
  DxVal ea = dxGlobalBuildEa64(e, in);
  DxVal val0 = dxGetVal(e, av[2]);
  DxVal val1 = is_cas ? dxGetVal(e, av[3]) : DX_VAL_NONE;
  V2Val exec_v = av[in->nargs - 1u];
  dxGuestRawAtomic(e, ea, dx_aop, is_cas, is_sub, val0, val1, 1, exec_v, DX_VAL_NONE,
                   in->type != V2_T_VOID, in->dst, v2_bb);
}

// Pack & emit buffer_store_format_* (cnt = 1..4) onto either static RawUAV handle (h != DX_VAL_NONE) or dynamic guest memory (bi != NULL).
static void dxEmitTypedStoreCommon(DxEmit *e, DxVal h, const DxBufInfo *bi, DxVal mode, int spec_mode,
                                   DxVal vidx, DxVal num_rec, const DxVal dv[4], unsigned cnt,
                                   V2Val exec_v, uint32_t v2_bb) {
  DxVal u = dxilConstUndef(e->m, DX_TY_I32);
  DxVal c0 = dxilConstI32(e->m, 0u), c1 = dxilConstI32(e->m, 1u), c2 = dxilConstI32(e->m, 2u), c3 = dxilConstI32(e->m, 3u);
  DxVal mff = dxilConstI32(e->m, 0xffu), mffff = dxilConstI32(e->m, 0xffffu);
  DxVal base_cond = DX_VAL_NONE;
  DxVal gh = h, gboff = DX_VAL_NONE;
  if (bi) {
    DxVal in_ap = DX_VAL_NONE;
    dxGuestBandHandle(e, bi->at64, 1, 1, &gh, &gboff, &in_ap);
    DxVal inb = dxilBinop(e->m, DX_TY_I1, DX_BIN_OR, bi->first, dxilCmp(e->m, DX_ICMP_NE, bi->room, c0), 0u);
    base_cond = dxilBinop(e->m, DX_TY_I1, DX_BIN_AND, in_ap, inb, 0u);
  } else if (num_rec != DX_VAL_NONE) {
    base_cond = dxilCmp(e->m, DX_ICMP_ULT, vidx, num_rec);
  }
  if (!dxExecAlways(e, exec_v, v2_bb)) {
    DxVal ev = dxGetVal(e, exec_v);
    base_cond = (base_cond != DX_VAL_NONE) ? dxilBinop(e->m, DX_TY_I1, DX_BIN_AND, ev, base_cond, 0u) : ev;
  }
  uint32_t cont_bb = 0u;
  if (base_cond != DX_VAL_NONE) {
    uint32_t st_bb = dxilAddBlock(e->m);
    cont_bb = dxilAddBlock(e->m);
    dxilCondBr(e->m, base_cond, st_bb, cont_bb);
    dxilSetBlock(e->m, st_bb);
  }

  // Mode-driven dispatch covering ALL 31 V# formats (0..30) regardless of instruction cnt (1..4)!
  DxVal v[4] = {
    (cnt >= 1u) ? dv[0] : c0, (cnt >= 2u) ? dv[1] : c0,
    (cnt >= 3u) ? dv[2] : c0, (cnt >= 4u) ? dv[3] : c0,
  };
  if (spec_mode >= 0 && spec_mode <= 30) {
    dxEmitTypedStoreSpec(e, gh, bi, gboff, (unsigned)spec_mode, vidx, v);
    if (base_cond != DX_VAL_NONE) {
      dxilBr(e->m, cont_bb);
      dxilSetBlock(e->m, cont_bb);
      e->blk_exit[v2_bb] = cont_bb;
    }
    return;
  }
  uint32_t m0_bb = dxilAddBlock(e->m), n0_bb = dxilAddBlock(e->m);
  uint32_t m4_bb = dxilAddBlock(e->m), n4_bb = dxilAddBlock(e->m);
  uint32_t m19_bb = dxilAddBlock(e->m), n19_bb = dxilAddBlock(e->m);
  uint32_t m5_bb = dxilAddBlock(e->m), n5_bb = dxilAddBlock(e->m);
  uint32_t b1_bb = dxilAddBlock(e->m), nb1_bb = dxilAddBlock(e->m);
  uint32_t b2_bb = dxilAddBlock(e->m), nb2_bb = dxilAddBlock(e->m);
  uint32_t b4p_bb = dxilAddBlock(e->m), b8p_bb = dxilAddBlock(e->m);
  uint32_t join_bb = dxilAddBlock(e->m);

  // 1) mode == 0 (R32)
  dxilCondBr(e->m, dxilCmp(e->m, DX_ICMP_EQ, mode, c0), m0_bb, n0_bb);
  dxilSetBlock(e->m, m0_bb);
  {
    DxVal o4 = bi ? dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, gboff, dxilConstI32(e->m, ~3u), 0u) : dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, vidx, c2, 0u);
    DxVal sa[10] = { dxilConstI32(e->m, DXOP_RAW_BUF_STORE), gh, o4, u, v[0], u, u, u, dxilConstI8(e->m, 1u), dxilConstI32(e->m, 4u) };
    dxilCall(e->m, DX_FN_RAW_BUF_STORE_I32, sa, 10u);
    dxilBr(e->m, join_bb);
  }
  // 2) mode == 4 (RG32)
  dxilSetBlock(e->m, n0_bb);
  dxilCondBr(e->m, dxilCmp(e->m, DX_ICMP_EQ, mode, dxilConstI32(e->m, 4u)), m4_bb, n4_bb);
  dxilSetBlock(e->m, m4_bb);
  {
    DxVal o8 = bi ? dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, gboff, dxilConstI32(e->m, ~3u), 0u) : dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, vidx, c3, 0u);
    DxVal sa[10] = { dxilConstI32(e->m, DXOP_RAW_BUF_STORE), gh, o8, u, v[0], v[1], u, u, dxilConstI8(e->m, 3u), dxilConstI32(e->m, 4u) };
    dxilCall(e->m, DX_FN_RAW_BUF_STORE_I32, sa, 10u);
    dxilBr(e->m, join_bb);
  }
  // 3) mode == 19 (RGB32)
  dxilSetBlock(e->m, n4_bb);
  dxilCondBr(e->m, dxilCmp(e->m, DX_ICMP_EQ, mode, dxilConstI32(e->m, 19u)), m19_bb, n19_bb);
  dxilSetBlock(e->m, m19_bb);
  {
    DxVal o12 = bi ? dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, gboff, dxilConstI32(e->m, ~3u), 0u) : dxilBinop(e->m, DX_TY_I32, DX_BIN_MUL, vidx, dxilConstI32(e->m, 12u), 0u);
    DxVal sa[10] = { dxilConstI32(e->m, DXOP_RAW_BUF_STORE), gh, o12, u, v[0], v[1], v[2], u, dxilConstI8(e->m, 7u), dxilConstI32(e->m, 4u) };
    dxilCall(e->m, DX_FN_RAW_BUF_STORE_I32, sa, 10u);
    dxilBr(e->m, join_bb);
  }
  // 4) mode == 5 (RGBA32)
  dxilSetBlock(e->m, n19_bb);
  dxilCondBr(e->m, dxilCmp(e->m, DX_ICMP_EQ, mode, dxilConstI32(e->m, 5u)), m5_bb, n5_bb);
  dxilSetBlock(e->m, m5_bb);
  {
    DxVal o16 = bi ? dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, gboff, dxilConstI32(e->m, ~3u), 0u) : dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, vidx, dxilConstI32(e->m, 4u), 0u);
    DxVal sa[10] = { dxilConstI32(e->m, DXOP_RAW_BUF_STORE), gh, o16, u, v[0], v[1], v[2], v[3], dxilConstI8(e->m, 15u), dxilConstI32(e->m, 4u) };
    dxilCall(e->m, DX_FN_RAW_BUF_STORE_I32, sa, 10u);
    dxilBr(e->m, join_bb);
  }
  // 5) eb == 1 (R8: 3, 22, 23, 24)
  dxilSetBlock(e->m, n5_bb);
  dxilCondBr(e->m, dxModeInMask(e, mode, 0x01C00008u), b1_bb, nb1_bb);
  dxilSetBlock(e->m, b1_bb);
  {
    DxVal p8_u  = dxCallBinI32(e, DXOP_UMIN, v[0], mff);
    DxVal p8_un = dxPackUnorm(e, v[0], 255.0f);
    DxVal p8_sn = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxPackSnorm(e, v[0], 127.0f), mff, 0u);
    DxVal p8_i  = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND,
                            dxCallBinI32(e, DXOP_IMIN, dxCallBinI32(e, DXOP_IMAX, v[0], dxilConstI32(e->m, (uint32_t)-128)), dxilConstI32(e->m, 127u)), mff, 0u);
    DxVal p8 = dxilSelect(e->m, DX_TY_I32, dxilCmp(e->m, DX_ICMP_EQ, mode, dxilConstI32(e->m, 22u)), p8_un,
               dxilSelect(e->m, DX_TY_I32, dxilCmp(e->m, DX_ICMP_EQ, mode, dxilConstI32(e->m, 23u)), p8_sn,
               dxilSelect(e->m, DX_TY_I32, dxilCmp(e->m, DX_ICMP_EQ, mode, dxilConstI32(e->m, 24u)), p8_i, p8_u)));
    dxRawSubStoreInBlock(e, gh, bi ? gboff : vidx, p8, 0);
    dxilBr(e->m, join_bb);
  }
  // 6) eb == 2 (R16: 1,11,20,25,26 or RG8: 2,27,28,29)
  dxilSetBlock(e->m, nb1_bb);
  dxilCondBr(e->m, dxModeInMask(e, mode, 0x3E100806u), b2_bb, nb2_bb);
  dxilSetBlock(e->m, b2_bb);
  {
    DxVal p16_u  = dxCallBinI32(e, DXOP_UMIN, v[0], mffff);
    DxVal p16_i  = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxCallBinI32(e, DXOP_IMIN, dxCallBinI32(e, DXOP_IMAX, v[0], dxilConstI32(e->m, (uint32_t)-32768)), dxilConstI32(e->m, 32767u)), mffff, 0u);
    DxVal p16_f  = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxF32ToF16(e, dxAsF32(e, v[0])), mffff, 0u);
    DxVal p16_un = dxPackUnorm(e, v[0], 65535.0f);
    DxVal p16_sn = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxPackSnorm(e, v[0], 32767.0f), mffff, 0u);
    DxVal p16 = dxilSelect(e->m, DX_TY_I32, dxilCmp(e->m, DX_ICMP_EQ, mode, dxilConstI32(e->m, 11u)), p16_f,
                dxilSelect(e->m, DX_TY_I32, dxilCmp(e->m, DX_ICMP_EQ, mode, dxilConstI32(e->m, 20u)), p16_i,
                dxilSelect(e->m, DX_TY_I32, dxilCmp(e->m, DX_ICMP_EQ, mode, dxilConstI32(e->m, 25u)), p16_un,
                dxilSelect(e->m, DX_TY_I32, dxilCmp(e->m, DX_ICMP_EQ, mode, dxilConstI32(e->m, 26u)), p16_sn, p16_u))));
    DxVal b8[2];
    for (unsigned k = 0; k < 2u; k++) {
      b8[k] = dxilSelect(e->m, DX_TY_I32, dxilCmp(e->m, DX_ICMP_EQ, mode, dxilConstI32(e->m, 27u)), dxPackUnorm(e, v[k], 255.0f),
              dxilSelect(e->m, DX_TY_I32, dxilCmp(e->m, DX_ICMP_EQ, mode, dxilConstI32(e->m, 28u)), dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxPackSnorm(e, v[k], 127.0f), mff, 0u),
              dxilSelect(e->m, DX_TY_I32, dxilCmp(e->m, DX_ICMP_EQ, mode, dxilConstI32(e->m, 29u)), dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxCallBinI32(e, DXOP_IMIN, dxCallBinI32(e, DXOP_IMAX, v[k], dxilConstI32(e->m, (uint32_t)-128)), dxilConstI32(e->m, 127u)), mff, 0u),
                         dxCallBinI32(e, DXOP_UMIN, v[k], mff))));
    }
    DxVal pk2 = dxilBinop(e->m, DX_TY_I32, DX_BIN_OR, b8[0], dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, b8[1], dxilConstI32(e->m, 8u), 0u), 0u);
    DxVal val16 = dxilSelect(e->m, DX_TY_I32, dxModeInMask(e, mode, 0x38000004u), pk2, p16);
    dxRawSubStoreInBlock(e, gh, bi ? gboff : dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, vidx, c1, 0u), val16, 1);
    dxilBr(e->m, join_bb);
  }
  // 7) eb == 4 packed (RG16: 6,10,12,13,21 or RGBA8: 7,14,15,30)
  dxilSetBlock(e->m, nb2_bb);
  dxilCondBr(e->m, dxModeInMask(e, mode, 0x4020F4C0u), b4p_bb, b8p_bb);
  dxilSetBlock(e->m, b4p_bb);
  {
    DxVal h16[2];
    for (unsigned k = 0; k < 2u; k++) {
      DxVal hu = dxCallBinI32(e, DXOP_UMIN, v[k], mffff);
      DxVal hi = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxCallBinI32(e, DXOP_IMIN, dxCallBinI32(e, DXOP_IMAX, v[k], dxilConstI32(e->m, (uint32_t)-32768)), dxilConstI32(e->m, 32767u)), mffff, 0u);
      DxVal hf = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxF32ToF16(e, dxAsF32(e, v[k])), mffff, 0u);
      DxVal hun = dxPackUnorm(e, v[k], 65535.0f);
      DxVal hsn = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxPackSnorm(e, v[k], 32767.0f), mffff, 0u);
      h16[k] = dxilSelect(e->m, DX_TY_I32, dxilCmp(e->m, DX_ICMP_EQ, mode, dxilConstI32(e->m, 10u)), hf,
               dxilSelect(e->m, DX_TY_I32, dxilCmp(e->m, DX_ICMP_EQ, mode, dxilConstI32(e->m, 12u)), hun,
               dxilSelect(e->m, DX_TY_I32, dxilCmp(e->m, DX_ICMP_EQ, mode, dxilConstI32(e->m, 13u)), hsn,
               dxilSelect(e->m, DX_TY_I32, dxilCmp(e->m, DX_ICMP_EQ, mode, dxilConstI32(e->m, 21u)), hi, hu))));
    }
    DxVal pk_rg16 = dxilBinop(e->m, DX_TY_I32, DX_BIN_OR, h16[0], dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, h16[1], dxilConstI32(e->m, 16u), 0u), 0u);
    DxVal b8[4];
    for (unsigned k = 0; k < 4u; k++) {
      DxVal bu  = dxCallBinI32(e, DXOP_UMIN, v[k], mff);
      DxVal bn  = dxPackUnorm(e, v[k], 255.0f);
      DxVal bs  = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxPackSnorm(e, v[k], 127.0f), mff, 0u);
      DxVal bi8 = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxCallBinI32(e, DXOP_IMIN, dxCallBinI32(e, DXOP_IMAX, v[k], dxilConstI32(e->m, (uint32_t)-128)), dxilConstI32(e->m, 127u)), mff, 0u);
      b8[k] = dxilSelect(e->m, DX_TY_I32, dxilCmp(e->m, DX_ICMP_EQ, mode, dxilConstI32(e->m, 14u)), bn,
              dxilSelect(e->m, DX_TY_I32, dxilCmp(e->m, DX_ICMP_EQ, mode, dxilConstI32(e->m, 15u)), bs,
              dxilSelect(e->m, DX_TY_I32, dxilCmp(e->m, DX_ICMP_EQ, mode, dxilConstI32(e->m, 30u)), bi8, bu)));
    }
    DxVal pk_rgba8 = dxilBinop(e->m, DX_TY_I32, DX_BIN_OR,
                               dxilBinop(e->m, DX_TY_I32, DX_BIN_OR, b8[0], dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, b8[1], dxilConstI32(e->m, 8u), 0u), 0u),
                               dxilBinop(e->m, DX_TY_I32, DX_BIN_OR, dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, b8[2], dxilConstI32(e->m, 16u), 0u),
                                         dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, b8[3], dxilConstI32(e->m, 24u), 0u), 0u), 0u);
    DxVal pk4 = dxilSelect(e->m, DX_TY_I32, dxModeInMask(e, mode, 0x4000C080u), pk_rgba8, pk_rg16);
    DxVal o4 = bi ? dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, gboff, dxilConstI32(e->m, ~3u), 0u) : dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, vidx, c2, 0u);
    DxVal sa4[10] = { dxilConstI32(e->m, DXOP_RAW_BUF_STORE), gh, o4, u, pk4, u, u, u, dxilConstI8(e->m, 1u), dxilConstI32(e->m, 4u) };
    dxilCall(e->m, DX_FN_RAW_BUF_STORE_I32, sa4, 10u);
    dxilBr(e->m, join_bb);
  }
  // 8) eb == 8 packed (RGBA16: 8, 9, 16, 17, 18)
  dxilSetBlock(e->m, b8p_bb);
  {
    DxVal is_m9  = dxilCmp(e->m, DX_ICMP_EQ, mode, dxilConstI32(e->m, 9u));
    DxVal is_m16 = dxilCmp(e->m, DX_ICMP_EQ, mode, dxilConstI32(e->m, 16u));
    DxVal is_m17 = dxilCmp(e->m, DX_ICMP_EQ, mode, dxilConstI32(e->m, 17u));
    DxVal is_m18 = dxilCmp(e->m, DX_ICMP_EQ, mode, dxilConstI32(e->m, 18u));
    DxVal h16[4];
    for (unsigned k = 0; k < 4u; k++) {
      DxVal hu  = dxCallBinI32(e, DXOP_UMIN, v[k], mffff);
      DxVal hi  = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxCallBinI32(e, DXOP_IMIN, dxCallBinI32(e, DXOP_IMAX, v[k], dxilConstI32(e->m, (uint32_t)-32768)), dxilConstI32(e->m, 32767u)), mffff, 0u);
      DxVal hf  = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxF32ToF16(e, dxAsF32(e, v[k])), mffff, 0u);
      DxVal hun = dxPackUnorm(e, v[k], 65535.0f);
      DxVal hsn = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxPackSnorm(e, v[k], 32767.0f), mffff, 0u);
      h16[k] = dxilSelect(e->m, DX_TY_I32, is_m9, hf, dxilSelect(e->m, DX_TY_I32, is_m16, hun, dxilSelect(e->m, DX_TY_I32, is_m17, hsn, dxilSelect(e->m, DX_TY_I32, is_m18, hi, hu))));
    }
    DxVal pk8_0 = dxilBinop(e->m, DX_TY_I32, DX_BIN_OR, h16[0], dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, h16[1], dxilConstI32(e->m, 16u), 0u), 0u);
    DxVal pk8_1 = dxilBinop(e->m, DX_TY_I32, DX_BIN_OR, h16[2], dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, h16[3], dxilConstI32(e->m, 16u), 0u), 0u);
    DxVal o8 = bi ? dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, gboff, dxilConstI32(e->m, ~3u), 0u) : dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, vidx, c3, 0u);
    DxVal sa8[10] = { dxilConstI32(e->m, DXOP_RAW_BUF_STORE), gh, o8, u, pk8_0, pk8_1, u, u, dxilConstI8(e->m, 3u), dxilConstI32(e->m, 4u) };
    dxilCall(e->m, DX_FN_RAW_BUF_STORE_I32, sa8, 10u);
    dxilBr(e->m, join_bb);
  }
  dxilSetBlock(e->m, join_bb);
  e->blk_exit[v2_bb] = join_bb;

  if (base_cond != DX_VAL_NONE) {
    dxilBr(e->m, cont_bb);
    dxilSetBlock(e->m, cont_bb);
    e->blk_exit[v2_bb] = cont_bb;
  }
}

// ---- LEAN_TABLE: formats known only at run time, by a table ----
// Four words a format (dxil_fmt.h says what they are): the bit each component starts at (a byte each), its width (a byte each, 0: missing), kind | bytes of the element << 8 | sub-word mask << 16 | exists << 24,
// and what a missing w reads as. Behind them, by width, 1 / (2^w - 1) and 1 / (2^(w-1) - 1).
enum { DXK_RAW, DXK_HALF, DXK_UNORM, DXK_SNORM, DXK_SNORM_PACKED, DXK_SINT, DXK_USCALED, DXK_SSCALED, DXK_SMALL };
static void dxFmtTable(uint32_t t[DX_FT_WORDS]) {
  memset(t, 0, DX_FT_WORDS * sizeof *t);
  for (uint32_t f = 0; f < 128u; f++) {
    static const uint8_t kWidth[15] = {0, 8, 16, 8, 32, 16, 0, 0, 0, 0, 8, 32, 16, 32, 32};
    DxFmtDesc d;
    uint32_t *r = t + 4u * f;
    r[3] = 0x3f800000u;
    if (!dxFmtDescribe(f, &d) || d.layout == DXF_L_NONE) continue;
    const int packed = d.legacy_mode < 0;
    unsigned w0 = kWidth[d.layout];
    for (unsigned k = 0; k < d.nch; k++) {
      r[0] |= (uint32_t)(packed ? d.off[k] : w0 * k) << (8u * k);
      r[1] |= (uint32_t)(packed ? d.bits[k] : w0) << (8u * k);
    }
    unsigned kind = DXK_RAW;
    if (w0 != 32u) switch (d.num) {
      case DXF_UNORM: kind = DXK_UNORM; break;
      case DXF_SNORM: kind = packed ? DXK_SNORM_PACKED : DXK_SNORM; break;
      case DXF_USCALED: kind = DXK_USCALED; break;
      case DXF_SSCALED: kind = DXK_SSCALED; break;
      case DXF_SINT: kind = DXK_SINT; break;
      case DXF_FLOAT: kind = packed ? DXK_SMALL : DXK_HALF; break;
      default: break;
    }
    r[2] = kind | (uint32_t)d.bytes << 8 | (d.bytes == 1u ? 3u : d.bytes == 2u ? 2u : 0u) << 16 | 1u << 24;
    r[3] = d.w_one;
  }
  for (unsigned w = 2; w <= 16u; w++) {
    float u = 1.0f / (float)((1u << w) - 1u), s = 1.0f / (float)((1u << (w - 1u)) - 1u);
    memcpy(t + DX_FT_WIDTHS + w, &u, 4);
    memcpy(t + DX_FT_WIDTHS + 32u + w, &s, 4);
  }
}
#define DXI(op, a, b) dxilBinop(e->m, DX_TY_I32, DX_BIN_##op, a, b, 0u)
#define DXK(v) dxilConstI32(e->m, v)
static DxVal dxFmtWord(DxEmit *e, DxVal at) {
  if (!e->ro_inited && !e->ft_inited) {
    uint32_t t[DX_FT_WORDS];
    dxFmtTable(t);
    if (dxilSetRodata(e->m, t, DX_FT_WORDS) != 0) dxFail(e, "dxilSetRodata oom");
    e->ft_inited = 1;
  }
  return dxilRodataLoad(e->m, at);
}
typedef struct { DxVal pos, width, info, one, kind, exists; } DxFmtRow;
static DxFmtRow dxFmtRow(DxEmit *e, DxVal w3) {
  DxVal at = DXI(AND, DXI(LSHR, w3, DXK(10u)), DXK(0x7fu << 2));
  DxFmtRow r = { dxFmtWord(e, at), dxFmtWord(e, DXI(OR, at, DXK(1u))), dxFmtWord(e, DXI(OR, at, DXK(2u))), dxFmtWord(e, DXI(OR, at, DXK(3u))), 0u, 0u };
  r.kind = DXI(AND, r.info, DXK(0xffu));
  r.exists = dxilCmp(e->m, DX_ICMP_NE, DXI(LSHR, r.info, DXK(24u)), DXK(0u));
  return r;
}
static DxVal dxByteOf(DxEmit *e, DxVal w, DxVal k8) { return DXI(AND, DXI(LSHR, w, k8), DXK(0xffu)); }
static DxVal dxIsKind(DxEmit *e, const DxFmtRow *r, unsigned k) { return dxilCmp(e->m, DX_ICMP_EQ, r->kind, DXK(k)); }
static DxVal dxWidthRatio(DxEmit *e, DxVal width, unsigned sign) { return dxAsF32(e, dxFmtWord(e, DXI(ADD, width, DXK(DX_FT_WIDTHS + 32u * sign)))); }
static DxVal dxFltOf(DxEmit *e, unsigned op, DxVal v) { return dxilCast(e->m, DX_TY_FLOAT, op, v); }

// dxEmitDynFormatLoad's result: of every wanted component only the field it names is cut out, and one branch goes to the arithmetic of the kind of number.
static void dxEmitTableLoad(DxEmit *e, const DxVal w[4], const DxBufInfo *bi, unsigned cnt, uint32_t v2_bb, DxVal parts[4], DxVal oobv[4]) {
  DxVal c0 = DXK(0u), bits[4], x[4], up[4], v[4], word[4], raw[4], s[4];
  DxFmtRow r = dxFmtRow(e, w[3]);
  DxVal lo = dxilCast(e->m, DX_TY_I32, DX_CAST_TRUNC, bi->at64);
  DxVal sub = DXI(SHL, DXI(AND, lo, DXI(AND, DXI(LSHR, r.info, DXK(16u)), DXK(3u))), DXK(3u));   // elements below a word start inside it
  if (cnt > 2u) dxGuestRawLoad(e, bi->at64, 4u, 1, raw);
  for (unsigned k = 0; k < cnt; k++) {
    s[k] = dxSelField(e, w[3], k);
    DxVal c8 = DXI(SHL, DXI(AND, s[k], DXK(3u)), DXK(3u)), pos = dxByteOf(e, r.pos, c8);
    bits[k] = dxByteOf(e, r.width, c8);
    word[k] = DXI(LSHR, pos, DXK(5u));
    DxVal d;
    if (cnt > 2u) {
      d = dxSelI32(e, dxilCmp(e->m, DX_ICMP_ULT, word[k], DXK(2u)), dxSelI32(e, dxilCmp(e->m, DX_ICMP_EQ, word[k], c0), raw[0], raw[1]),
                   dxSelI32(e, dxilCmp(e->m, DX_ICMP_EQ, word[k], DXK(2u)), raw[2], raw[3]));
    } else {
      dxGuestRawLoad(e, dxilBinop(e->m, DX_TY_I64, DX_BIN_ADD, bi->at64, dxilCast(e->m, DX_TY_I64, DX_CAST_ZEXT, DXI(SHL, word[k], DXK(2u))), 0u), 1u, 1, &d);
    }
    up[k] = DXI(AND, DXI(SUB, DXK(32u), bits[k]), DXK(31u));
    x[k] = DXI(AND, DXI(LSHR, d, DXI(ADD, DXI(AND, pos, DXK(31u)), sub)), DXI(LSHR, DXK(~0u), up[k]));
  }
  DxArms a;
  dxArmsOpen(e, &a);
  uint32_t no = dxArmIf(e, dxIsKind(e, &r, DXK_RAW));
  dxArmEnd(e, &a, x);
  dxilSetBlock(e->m, no);
  no = dxArmIf(e, dxIsKind(e, &r, DXK_HALF));
  for (unsigned k = 0; k < cnt; k++) v[k] = dxFromF32(e, dxF16ToF32(e, x[k]));
  dxArmEnd(e, &a, v);
  dxilSetBlock(e->m, no);
  no = dxArmIf(e, dxIsKind(e, &r, DXK_UNORM));
  for (unsigned k = 0; k < cnt; k++) {
    DxVal d = dxFltOf(e, DX_CAST_SITOFP, DXI(SUB, c0, DXI(LSHR, DXK(~0u), up[k])));   // -(2^width - 1)
    v[k] = dxFromF32(e, dxRatioF32V(e, dxFltOf(e, DX_CAST_UITOFP, x[k]), dxWidthRatio(e, bits[k], 0u), d));
  }
  dxArmEnd(e, &a, v);
  dxilSetBlock(e->m, no);
  no = dxArmIf(e, dxIsKind(e, &r, DXK_SMALL));
  for (unsigned k = 0; k < cnt; k++) {   // 5 bits of exponent as in a half: the same number once it stands at the half's place
    DxVal h = DXI(SHL, x[k], DXI(AND, DXI(SUB, DXK(15u), bits[k]), DXK(15u)));
    v[k] = dxSelI32(e, dxilCmp(e->m, DX_ICMP_UGE, h, DXK(31u << 10)), DXI(OR, DXI(SHL, DXI(AND, h, DXK(0x3ffu)), DXK(13u)), DXK(0x7f800000u)), dxFromF32(e, dxF16ToF32(e, h)));
  }
  dxArmEnd(e, &a, v);
  dxilSetBlock(e->m, no);
  no = dxArmIf(e, dxIsKind(e, &r, DXK_USCALED));
  for (unsigned k = 0; k < cnt; k++) v[k] = dxFromF32(e, dxFltOf(e, DX_CAST_UITOFP, x[k]));
  dxArmEnd(e, &a, v);
  dxilSetBlock(e->m, no);
  DxVal sn[4], sf[4];   // the signed ones
  for (unsigned k = 0; k < cnt; k++) { sn[k] = DXI(ASHR, DXI(SHL, x[k], up[k]), up[k]); sf[k] = dxFltOf(e, DX_CAST_SITOFP, sn[k]); }
  no = dxArmIf(e, dxIsKind(e, &r, DXK_SNORM));
  for (unsigned k = 0; k < cnt; k++)
    v[k] = dxFromF32(e, dxCallBinF32(e, DXOP_FMAX, dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_MUL, sf[k], dxWidthRatio(e, bits[k], 1u), 0u), dxilConstF32(e->m, -1.0f)));
  dxArmEnd(e, &a, v);
  dxilSetBlock(e->m, no);
  no = dxArmIf(e, dxIsKind(e, &r, DXK_SNORM_PACKED));
  for (unsigned k = 0; k < cnt; k++) {
    DxVal d = dxFltOf(e, DX_CAST_SITOFP, DXI(SUB, c0, DXI(LSHR, DXI(LSHR, DXK(~0u), up[k]), DXK(1u))));
    v[k] = dxFromF32(e, dxCallBinF32(e, DXOP_FMAX, dxRatioF32V(e, sf[k], dxWidthRatio(e, bits[k], 1u), d), dxilConstF32(e->m, -1.0f)));
  }
  dxArmEnd(e, &a, v);
  dxilSetBlock(e->m, no);
  DxVal si = dxIsKind(e, &r, DXK_SINT);
  for (unsigned k = 0; k < cnt; k++) v[k] = dxSelI32(e, si, sn[k], dxFromF32(e, sf[k]));
  dxArmEnd(e, &a, v);
  dxArmsJoin(e, &a, cnt, v);
  for (unsigned k = 0; k < cnt; k++) {
    // A component the format does not have reads 0, w the format's one; the selector 1 reads one, 0, 2 and 3 read 0.
    DxVal w1 = dxilBinop(e->m, DX_TY_I1, DX_BIN_AND, r.exists, dxilCmp(e->m, DX_ICMP_EQ, s[k], DXK(7u)), 0u);
    DxVal got = dxSelI32(e, dxilCmp(e->m, DX_ICMP_NE, bits[k], c0), v[k], dxSelI32(e, w1, r.one, c0));
    oobv[k] = dxSelI32(e, dxilCmp(e->m, DX_ICMP_EQ, s[k], DXK(1u)), r.one, c0);
    parts[k] = dxSelI32(e, dxilCmp(e->m, DX_ICMP_UGE, s[k], DXK(4u)), got, oobv[k]);
  }
  e->blk_exit[v2_bb] = dxilCurBlock(e->m);
}

// A store through a descriptor: every component encoded by the one kind the format has, put at its place, and the element's words written.
static void dxEmitTableStore(DxEmit *e, const DxVal w[4], const DxBufInfo *bi, const DxVal src[4], V2Val exec_v, uint32_t v2_bb) {
  DxVal c0 = DXK(0u), u = dxilConstUndef(e->m, DX_TY_I32), h, boff, in_ap, x[4], c[4], v[4], bits[4], pos[4], mask[4];
  DxFmtRow r = dxFmtRow(e, w[3]);
  dxGuestBandHandle(e, bi->at64, 1, 1, &h, &boff, &in_ap);
  DxVal go = dxilBinop(e->m, DX_TY_I1, DX_BIN_OR, bi->first, dxilCmp(e->m, DX_ICMP_NE, bi->room, c0), 0u);
  go = dxilBinop(e->m, DX_TY_I1, DX_BIN_AND, dxilBinop(e->m, DX_TY_I1, DX_BIN_AND, in_ap, go, 0u), r.exists, 0u);
  if (!dxExecAlways(e, exec_v, v2_bb)) go = dxilBinop(e->m, DX_TY_I1, DX_BIN_AND, dxGetVal(e, exec_v), go, 0u);
  uint32_t st_bb = dxilAddBlock(e->m), cont = dxilAddBlock(e->m);
  dxilCondBr(e->m, go, st_bb, cont);
  dxilSetBlock(e->m, st_bb);
  DxVal sel = DXI(AND, w[3], DXK(0xfffu));
  DxArms a;
  dxArmsOpen(e, &a);
  uint32_t no = dxArmIf(e, dxilCmp(e->m, DX_ICMP_EQ, sel, DXK(0xfacu)));   // X, Y, Z, W
  dxArmEnd(e, &a, src);
  dxilSetBlock(e->m, no);
  for (unsigned k = 0; k < 4u; k++) {   // component k takes the first source whose selector names it
    v[k] = c0;
    for (unsigned j = 4u; j-- > 0u;) v[k] = dxSelI32(e, dxilCmp(e->m, DX_ICMP_EQ, dxSelField(e, sel, j), DXK(4u + k)), src[j], v[k]);
  }
  dxArmEnd(e, &a, v);
  dxArmsJoin(e, &a, 4u, x);
  for (unsigned k = 0; k < 4u; k++) {
    bits[k] = dxByteOf(e, r.width, DXK(8u * k));
    pos[k] = dxByteOf(e, r.pos, DXK(8u * k));
    mask[k] = DXI(LSHR, DXK(~0u), DXI(AND, DXI(SUB, DXK(32u), bits[k]), DXK(31u)));
  }
  dxArmsOpen(e, &a);
  no = dxArmIf(e, dxIsKind(e, &r, DXK_RAW));
  for (unsigned k = 0; k < 4u; k++) v[k] = dxCallBinI32(e, DXOP_UMIN, x[k], mask[k]);
  dxArmEnd(e, &a, v);
  dxilSetBlock(e->m, no);
  no = dxArmIf(e, dxIsKind(e, &r, DXK_HALF));
  for (unsigned k = 0; k < 4u; k++) v[k] = DXI(AND, dxF32ToF16(e, dxAsF32(e, x[k])), DXK(0xffffu));
  dxArmEnd(e, &a, v);
  dxilSetBlock(e->m, no);
  no = dxArmIf(e, dxIsKind(e, &r, DXK_UNORM));
  for (unsigned k = 0; k < 4u; k++) v[k] = dxPackUnormV(e, x[k], dxFltOf(e, DX_CAST_UITOFP, mask[k]));
  dxArmEnd(e, &a, v);
  dxilSetBlock(e->m, no);
  no = dxArmIf(e, dxIsKind(e, &r, DXK_SMALL));
  for (unsigned k = 0; k < 4u; k++) v[k] = k == 3u ? c0 : dxToSmall(e, x[k], dxilCmp(e->m, DX_ICMP_EQ, bits[k], DXK(11u)));
  dxArmEnd(e, &a, v);
  dxilSetBlock(e->m, no);
  no = dxArmIf(e, dxilBinop(e->m, DX_TY_I1, DX_BIN_OR, dxIsKind(e, &r, DXK_SNORM), dxIsKind(e, &r, DXK_SNORM_PACKED), 0u));
  for (unsigned k = 0; k < 4u; k++) v[k] = DXI(AND, dxPackSnormV(e, x[k], dxFltOf(e, DX_CAST_UITOFP, DXI(LSHR, mask[k], DXK(1u)))), mask[k]);
  dxArmEnd(e, &a, v);
  dxilSetBlock(e->m, no);
  no = dxArmIf(e, dxIsKind(e, &r, DXK_USCALED));
  for (unsigned k = 0; k < 4u; k++) v[k] = dxCallBinI32(e, DXOP_UMIN, dxF2uSat(e, dxAsF32(e, x[k])), mask[k]);
  dxArmEnd(e, &a, v);
  dxilSetBlock(e->m, no);
  DxVal si = dxIsKind(e, &r, DXK_SINT);   // SINT and SSCALED
  for (unsigned k = 0; k < 4u; k++) {
    DxVal half = DXI(LSHR, mask[k], DXK(1u)), i = dxSelI32(e, si, x[k], dxF2iSat(e, dxAsF32(e, x[k])));
    v[k] = DXI(AND, dxCallBinI32(e, DXOP_IMIN, dxCallBinI32(e, DXOP_IMAX, i, DXI(SUB, DXK(~0u), half)), half), mask[k]);
  }
  dxArmEnd(e, &a, v);
  dxArmsJoin(e, &a, 4u, c);
  DxVal w0 = c[0];
  for (unsigned k = 0; k < 4u; k++) if (k) c[k] = dxSelI32(e, dxilCmp(e->m, DX_ICMP_NE, bits[k], c0), c[k], c0);
  for (unsigned k = 1; k < 4u; k++) w0 = DXI(OR, w0, dxSelI32(e, dxilCmp(e->m, DX_ICMP_ULT, pos[k], DXK(32u)), DXI(SHL, c[k], DXI(AND, pos[k], DXK(31u))), c0));
  DxVal bytes = DXI(AND, DXI(LSHR, r.info, DXK(8u)), DXK(0xffu)), o = DXI(AND, boff, DXK(~3u));
  uint32_t end = dxilAddBlock(e->m);
#define DXSTORE(a0, a1, a2, a3, comps) do { DxVal sa[10] = { DXK(DXOP_RAW_BUF_STORE), h, o, u, a0, a1, a2, a3, dxilConstI8(e->m, comps), DXK(4u) }; dxilCall(e->m, DX_FN_RAW_BUF_STORE_I32, sa, 10u); dxilBr(e->m, end); } while (0)
  no = dxArmIf(e, dxilCmp(e->m, DX_ICMP_EQ, bytes, DXK(4u)));
  DXSTORE(w0, u, u, u, 1u);
  dxilSetBlock(e->m, no);
  no = dxArmIf(e, dxilCmp(e->m, DX_ICMP_EQ, bytes, DXK(8u)));
  DXSTORE(w0, dxSelI32(e, dxilCmp(e->m, DX_ICMP_EQ, bits[0], DXK(32u)), c[1], DXI(OR, c[2], DXI(SHL, c[3], DXK(16u)))), u, u, 3u);
  dxilSetBlock(e->m, no);
  no = dxArmIf(e, dxilCmp(e->m, DX_ICMP_EQ, bytes, DXK(16u)));
  DXSTORE(c[0], c[1], c[2], c[3], 15u);
  dxilSetBlock(e->m, no);
  no = dxArmIf(e, dxilCmp(e->m, DX_ICMP_EQ, bytes, DXK(12u)));
  DXSTORE(c[0], c[1], c[2], u, 7u);
  dxilSetBlock(e->m, no);
  no = dxArmIf(e, dxilCmp(e->m, DX_ICMP_EQ, bytes, DXK(2u)));
  dxRawSubStoreInBlock(e, h, boff, w0, 1);
  dxilBr(e->m, end);
  dxilSetBlock(e->m, no);
  dxRawSubStoreInBlock(e, h, boff, w0, 0);
  dxilBr(e->m, end);
#undef DXSTORE
  dxilSetBlock(e->m, end);
  dxilBr(e->m, cont);
  dxilSetBlock(e->m, cont);
  e->blk_exit[v2_bb] = cont;
}
#undef DXI
#undef DXK

static void dxEmitDynFormatStore(DxEmit *e, const DxVal w[4], DxBufInfo bi, DxVal vidx, const DxVal dv[4], unsigned cnt, V2Val exec_v, uint32_t v2_bb) {
  // formats.metal g_put: dst_sel the other way (component k takes the first source whose selector names it),
  // SCALED through g_f2u / g_f2i and the UINT / SINT twin's packing, packed layouts encoded into one dword
  // (stored as mode 0), no element writes nothing (the element reads as out of bounds).
  DxVal c0 = dxilConstI32(e->m, 0u);
  DxVal fmt = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, w[3], dxilConstI32(e->m, 12u), 0u), dxilConstI32(e->m, 0x7fu), 0u);
  DxVal sel = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, w[3], dxilConstI32(e->m, 0xfffu), 0u);
  DxVal src[4], x[4], xs[4];
  for (unsigned k = 0; k < 4u; k++) src[k] = k < cnt ? dv[k] : c0;
  if (dxLean() & LEAN_TABLE) { dxEmitTableStore(e, w, &bi, src, exec_v, v2_bb); return; }
  for (unsigned k = 0; k < 4u; k++) {
    x[k] = c0;
    for (unsigned j = 4u; j-- > 0u;)
      x[k] = dxSelI32(e, dxilCmp(e->m, DX_ICMP_EQ, dxSelField(e, sel, j), dxilConstI32(e->m, 4u + k)), src[j], x[k]);
  }
  DxVal scaled = dxFmtIn(e, fmt, DXFS_SCALED), ss = dxFmtIn(e, fmt, DXFS_SSCALED), packed = dxFmtIn(e, fmt, DXFS_PACKED);
  DxVal any = dxilBinop(e->m, DX_TY_I1, DX_BIN_OR, dxilBinop(e->m, DX_TY_I1, DX_BIN_OR, dxFmtIn(e, fmt, DXFS_LEGACY), scaled, 0u), packed, 0u);
  for (unsigned k = 0; k < 4u; k++)
    xs[k] = dxSelI32(e, scaled, dxSelI32(e, ss, dxF2iSat(e, dxAsF32(e, x[k])), dxF2uSat(e, dxAsF32(e, x[k]))), x[k]);
  DxPackedSel psel = dxPackedSel(e, fmt);
  xs[0] = dxSelI32(e, packed, dxEncodePackedDyn(e, &psel, x), xs[0]);
  DxVal mode = dxSelK(e, packed, 0u, dxFmtToMode(e, dxSelI32(e, scaled, dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, fmt, dxilConstI32(e->m, 2u), 0u), fmt)));
  bi.first = dxilBinop(e->m, DX_TY_I1, DX_BIN_AND, bi.first, any, 0u);
  bi.room = dxSelI32(e, any, bi.room, c0);
  dxEmitTypedStoreCommon(e, DX_VAL_NONE, &bi, mode, -1, vidx, DX_VAL_NONE, xs, 4u, exec_v, v2_bb);
}

static void dxEmitBufStore(DxEmit *e, const V2Inst *in, uint32_t iid, uint32_t v2_bb) {
  const Inst *inst = &e->fn->c->op[in->aux0].i;
  const char *nm = inst->row->name, *rest = strchr(nm, '_');
  if (!rest) { dxFail(e, "BUF_STORE bad name %s", nm); return; }
  rest++;
  unsigned cnt = in->aux1 & 0xffu, imm_off = instField(inst, 0, 12);
  int is_d16 = (in->aux1 & 0x100u) != 0u;
  int typed = (inst->row->enc == E_MTBUF);
  if (cnt == 0u || cnt > 4u) {
    dxFail(e, "BUF_STORE unsupported %s cnt=%u d16=%d", nm, cnt, is_d16);
    return;
  }
  uint32_t bp_slot = e->inst_bp_slot[iid];
  uint16_t raw_uw = 0xffffu;
  uint32_t raw_off = 0u;
  if (bp_slot == 0xfffeu && e->inst_raw_uw[iid] != 0xffffu) {
    raw_uw = e->inst_raw_uw[iid];
    raw_off = e->inst_raw_off[iid];
  } else if (bp_slot == UINT32_MAX || bp_slot == 0xfffeu) {
    for (uint32_t u = 0; u < e->bp->nuses; u++) {
      const BindUse *bu = &e->bp->uses[u];
      if (bu->effect_id == iid && (bu->flags & BIND_F_STATIC) && bu->user_word != 0xffffu) {
        bp_slot = 0xfffeu;
        raw_uw = bu->user_word;
        raw_off = bu->first_byte;
        break;
      }
    }
  }
  const V2Val *av = e->fn->args + in->arg_off;
  DxVal vidx = dxGetVal(e, av[4]);
  if (is_d16) {
    dxTbTap(GPUC2_TB_D16, typed ? instField(inst, 19, 7) : GPUC2_TB_FMT_RUNTIME, cnt, 1);
    dxEmitD16(e, in, v2_bb, bp_slot, raw_uw, raw_off, vidx);
    return;
  }
  DxVal voff = dxGetVal(e, av[5]);
  DxVal soff = dxGetVal(e, av[6]);
  DxVal u32_undef = dxilConstUndef(e->m, DX_TY_I32);
  DxVal dv[4] = { u32_undef, u32_undef, u32_undef, u32_undef };
  for (unsigned k = 0; k < cnt; k++) dv[k] = dxGetVal(e, av[7u + k]);
  V2Val exec_v = av[in->nargs - 1u];

  if (bp_slot == UINT32_MAX || typed) {
    DxVal w[4] = { dxGetVal(e, av[0]), dxGetVal(e, av[1]), dxGetVal(e, av[2]), dxGetVal(e, av[3]) };
    if (!strncmp(rest, "store_dword", 11)) {
      dxEmitDynBufDwordStore(e, w, vidx, voff, soff, imm_off, dv, cnt, exec_v, v2_bb);
      return;
    }
    if (!strcmp(rest, "store_byte") || !strcmp(rest, "store_short")) {
      int is16 = !strcmp(rest, "store_short");
      DxBufInfo bi = dxDecodeBufDesc(e, w, vidx, voff, soff, imm_off);
      DxVal inb = dxilCmp(e->m, DX_ICMP_ULE, dxilConstI32(e->m, is16 ? 2u : 1u), bi.room);
      dxGuestSubStore(e, bi.at64, dv[0], is16, 1, exec_v, inb, v2_bb);
      return;
    }
    if (!strncmp(rest, "store_format_", 13)) {
      dxTbTap(typed ? GPUC2_TB_MTBUF : GPUC2_TB_DYN, typed ? instField(inst, 19, 7) : GPUC2_TB_FMT_RUNTIME, cnt, 1);
      DxBufInfo bi = dxDecodeBufDesc(e, w, vidx, voff, soff, imm_off);
      if (typed) {
        // Legacy modes only (none of the title's MTBUF stores is SCALED or packed: R86-24a census). formats.metal
        // writes nothing for no element; any other format fails closed instead of storing one raw dword.
        uint32_t tf = instField(inst, 19, 7);
        DxFmtDesc fd;
        int known = dxFmtDescribe(tf, &fd);
        if (known && fd.layout == DXF_L_NONE) return;
        if (!known || fd.legacy_mode < 0 || fd.num == DXF_USCALED || fd.num == DXF_SSCALED) {
          dxFail(e, "MTBUF store unsupported fmt %u", tf);
          return;
        }
        dxEmitTypedStoreCommon(e, DX_VAL_NONE, &bi, DX_VAL_NONE, fd.legacy_mode, vidx, DX_VAL_NONE, dv, cnt, exec_v, v2_bb);
      } else {
        dxEmitDynFormatStore(e, w, bi, vidx, dv, cnt, exec_v, v2_bb);
      }
      return;
    }
    dxFail(e, "BUF_STORE dyn unsupported %s", nm);
    return;
  }

  if (!strncmp(rest, "store_format_", 13)) {
    uint32_t vc5 = 0u, vc6 = 0u;
    if (imm_off != 0u || !(dxTryConstU32(e, av[5], &vc5) && vc5 == 0u) || !(dxTryConstU32(e, av[6], &vc6) && vc6 == 0u)) {
      dxFail(e, "BUF_STORE format nonzero offset");
      return;
    }
    uint32_t ridx = dxAllocResIdxEx(e, (uint16_t)bp_slot, raw_uw, raw_off, DX_BIND_TYPED_UAV, 0u, 0u);
    if (ridx == UINT32_MAX) return;
    DxVal h = dxGetResHandleEx(e, (uint16_t)bp_slot, raw_uw, raw_off, DX_BIND_TYPED_UAV, 0u, 0u);
    DxVal num_rec = dxGetBufSize(e, ridx);
    uint8_t sp = e->abi->res_heap[ridx].atomic_u32;
    int sm = (sp >= 1u && sp <= 31u) ? (int)(sp - 1u) : -1;
    dxTbTap(sm >= 0 ? GPUC2_TB_SLOT_SPEC : GPUC2_TB_SLOT_RT, GPUC2_TB_FMT_RUNTIME, cnt, 1);
    DxVal mode = (sm >= 0) ? DX_VAL_NONE : dxGetUserWord(e, 256u + ridx);
    dxEmitTypedStoreCommon(e, h, NULL, mode, sm, vidx, num_rec, dv, cnt, exec_v, v2_bb);
    return;
  }

  if (strncmp(rest, "store_dword", 11) != 0 && strcmp(rest, "store_byte") != 0 && strcmp(rest, "store_short") != 0) {
    dxFail(e, "BUF_STORE unsupported %s slot=%u cnt=%u", nm, bp_slot, cnt);
    return;
  }
  uint32_t ridx = dxAllocResIdxEx(e, (uint16_t)bp_slot, raw_uw, raw_off, DX_BIND_RAW_UAV, 0u, 0u);
  if (ridx == UINT32_MAX) return;
  DxVal h = dxGetResHandleEx(e, (uint16_t)bp_slot, raw_uw, raw_off, DX_BIND_RAW_UAV, 0u, 0u);
  DxVal off = dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, voff, soff, 0u);
  if (imm_off) off = dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, off, dxilConstI32(e->m, imm_off), 0u);
  uint32_t vc = 0u;
  if (!(dxTryConstU32(e, av[4], &vc) && vc == 0u)) {
    DxVal stride = (bp_slot < e->bp->nslots) ? dxGetUserWord(e, 128u + bp_slot) : dxGetUserWord(e, 256u + ridx);
    off = dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, off, dxilBinop(e->m, DX_TY_I32, DX_BIN_MUL, vidx, stride, 0u), 0u);
  }
  if (!strncmp(rest, "store_dword", 11)) {
    dxEmitRawBufStoreGuarded(e, ridx, h, off, dv, cnt, exec_v, v2_bb);
    return;
  }
  int is16 = !strcmp(rest, "store_short");
  DxVal buf_bytes = dxGetBufSize(e, ridx);
  DxVal chk_off = is16 ? dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, off, dxilConstI32(e->m, ~1u), 0u) : off;
  DxVal inb = is16
    ? dxilBinop(e->m, DX_TY_I1, DX_BIN_AND, dxilCmp(e->m, DX_ICMP_ULT, chk_off, buf_bytes),
                dxilCmp(e->m, DX_ICMP_UGE, dxilBinop(e->m, DX_TY_I32, DX_BIN_SUB, buf_bytes, chk_off, 0u), dxilConstI32(e->m, 2u)), 0u)
    : dxilCmp(e->m, DX_ICMP_ULT, chk_off, buf_bytes);
  DxVal cond = dxExecAlways(e, exec_v, v2_bb) ? inb : dxilBinop(e->m, DX_TY_I1, DX_BIN_AND, dxGetVal(e, exec_v), inb, 0u);
  uint32_t st_bb = dxilAddBlock(e->m), cont_bb = dxilAddBlock(e->m);
  dxilCondBr(e->m, cond, st_bb, cont_bb);
  dxilSetBlock(e->m, st_bb);
  dxRawSubStoreInBlock(e, h, off, dv[0], is16);
  dxilBr(e->m, cont_bb);
  dxilSetBlock(e->m, cont_bb);
  e->blk_exit[v2_bb] = cont_bb;
}

static void dxEmitBufAtomic(DxEmit *e, const V2Inst *in, uint32_t iid, uint32_t v2_bb) {
  const Inst *inst = &e->fn->c->op[in->aux0].i;
  const char *nm = inst->row->name, *rest = strchr(nm, '_');
  if (!rest || strncmp(rest + 1, "atomic_", 7) != 0) { dxFail(e, "BUF_ATOMIC bad %s", nm); return; }
  const char *aop = rest + 8;
  uint32_t dx_aop = UINT32_MAX; int is_cas = 0, is_sub = 0;
  if (!dxMapAtomicOp(aop, &dx_aop, &is_cas, &is_sub)) { dxFail(e, "BUF_ATOMIC unsupported %s", nm); return; }
  uint32_t bp_slot = e->inst_bp_slot[iid];
  uint16_t raw_uw = 0xffffu;
  uint32_t raw_off = 0u;
  if (bp_slot == 0xfffeu && e->inst_raw_uw[iid] != 0xffffu) {
    raw_uw = e->inst_raw_uw[iid];
    raw_off = e->inst_raw_off[iid];
  } else if (bp_slot == UINT32_MAX || bp_slot == 0xfffeu) {
    for (uint32_t u = 0; u < e->bp->nuses; u++) {
      const BindUse *bu = &e->bp->uses[u];
      if (bu->effect_id == iid && (bu->flags & BIND_F_STATIC) && bu->user_word != 0xffffu) {
        bp_slot = 0xfffeu;
        raw_uw = bu->user_word;
        raw_off = bu->first_byte;
        break;
      }
    }
  }
  const V2Val *av = e->fn->args + in->arg_off;
  unsigned imm_off = instField(inst, 0, 12);
  DxVal vidx = dxGetVal(e, av[4]);
  DxVal voff = dxGetVal(e, av[5]);
  DxVal soff = dxGetVal(e, av[6]);
  DxVal val0 = dxGetVal(e, av[7]);
  DxVal val1 = is_cas ? dxGetVal(e, av[8]) : DX_VAL_NONE;
  V2Val exec_v = av[in->nargs - 1u];

  if (bp_slot == UINT32_MAX) {
    DxVal w[4] = { dxGetVal(e, av[0]), dxGetVal(e, av[1]), dxGetVal(e, av[2]), dxGetVal(e, av[3]) };
    DxBufInfo bi = dxDecodeBufDesc(e, w, vidx, voff, soff, imm_off);
    DxVal inb = dxilBinop(e->m, DX_TY_I1, DX_BIN_OR, bi.first, dxilCmp(e->m, DX_ICMP_ULE, dxilConstI32(e->m, 4u), bi.room), 0u);
    dxGuestRawAtomic(e, bi.at64, dx_aop, is_cas, is_sub, val0, val1, 1, exec_v, inb,
                     in->type != V2_T_VOID, in->dst, v2_bb);
    return;
  }

  uint32_t ridx = dxAllocResIdxEx(e, (uint16_t)bp_slot, raw_uw, raw_off, DX_BIND_RAW_UAV, 0u, 0u);
  if (ridx == UINT32_MAX) return;
  DxVal h = dxGetResHandleEx(e, (uint16_t)bp_slot, raw_uw, raw_off, DX_BIND_RAW_UAV, 0u, 0u);
  DxVal off = dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, voff, soff, 0u);
  if (imm_off) off = dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, off, dxilConstI32(e->m, imm_off), 0u);
  uint32_t vc = 0u;
  if (!(dxTryConstU32(e, av[4], &vc) && vc == 0u)) {
    DxVal stride = (bp_slot < e->bp->nslots) ? dxGetUserWord(e, 128u + bp_slot) : dxGetUserWord(e, 256u + ridx);
    off = dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, off, dxilBinop(e->m, DX_TY_I32, DX_BIN_MUL, vidx, stride, 0u), 0u);
  }
  if (is_sub) val0 = dxilBinop(e->m, DX_TY_I32, DX_BIN_SUB, dxilConstI32(e->m, 0u), val0, 0u);
  DxVal buf_bytes = dxGetBufSize(e, ridx);
  DxVal off_ok = dxilCmp(e->m, DX_ICMP_ULT, off, buf_bytes);
  DxVal rem = dxilBinop(e->m, DX_TY_I32, DX_BIN_SUB, buf_bytes, off, 0u);
  DxVal inb = dxilBinop(e->m, DX_TY_I1, DX_BIN_AND, off_ok,
                        dxilCmp(e->m, DX_ICMP_UGE, rem, dxilConstI32(e->m, 4u)), 0u);
  DxVal cond = dxExecAlways(e, exec_v, v2_bb) ? inb : dxilBinop(e->m, DX_TY_I1, DX_BIN_AND, dxGetVal(e, exec_v), inb, 0u);
  uint32_t pre_bb = dxilCurBlock(e->m);
  uint32_t op_bb = dxilAddBlock(e->m), cont_bb = dxilAddBlock(e->m);
  dxilCondBr(e->m, cond, op_bb, cont_bb);
  dxilSetBlock(e->m, op_bb);
  uint32_t exit_bb = op_bb;
  DxVal res = dxRawAtomicInBlock(e, h, off, dx_aop, is_cas, val0, val1, &exit_bb);
  dxilBr(e->m, cont_bb);
  dxilSetBlock(e->m, cont_bb);
  e->blk_exit[v2_bb] = cont_bb;
  if (in->type != V2_T_VOID && in->dst < e->fn->nval) {
    DxVal phi = dxilPhi(e->m, DX_TY_I32);
    dxilPhiAdd(e->m, phi, res, exit_bb);
    dxilPhiAdd(e->m, phi, dxilConstI32(e->m, 0u), pre_bb);
    e->vmap[in->dst] = phi;
  }
}

static DxVal dxGetFlatTid(DxEmit *e) {
  if (e->is_pixel) { dxFail(e, "flat_tid in PS"); return dxilConstI32(e->m, 0u); }
  if (e->flat_tid != DX_VAL_NONE) return e->flat_tid;
  uint32_t saved_bb = dxilCurBlock(e->m);
  dxilSetBlock(e->m, e->prologue_bb);
  DxVal fa[1] = { dxilConstI32(e->m, DXOP_FLAT_TID_IN_GROUP) };
  e->flat_tid = dxilCall(e->m, DX_FN_FLAT_TID_IN_GROUP, fa, 1u);
  dxilSetBlock(e->m, saved_bb);
  return e->flat_tid;
}

static DxVal dxGetLaneIdx(DxEmit *e) {
  if (e->fn->c->p->stage == GPU_VERTEX) return dxilConstI32(e->m, 0);
  dxilAddSfi0(e->m, DX_SFI_WAVE_OPS);
  DxVal la[1] = { dxilConstI32(e->m, DXOP_WAVE_LANE_IDX) };
  return dxilCall(e->m, DX_FN_WAVE_LANE_IDX, la, 1u);
}

static void dxEmitDppLaneVal(DxEmit *e, uint32_t w, int eight, DxVal lane, DxVal *out_src_lane, DxVal *out_in_bounds) {
  *out_in_bounds = dxilConstI1(e->m, true);
  if (eight) {
    DxVal sh = dxilBinop(e->m, DX_TY_I32, DX_BIN_MUL, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, lane, dxilConstI32(e->m, 7u), 0u), dxilConstI32(e->m, 3u), 0u);
    DxVal sel = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, dxilConstI32(e->m, w >> 8), sh, 0u), dxilConstI32(e->m, 7u), 0u);
    *out_src_lane = dxilBinop(e->m, DX_TY_I32, DX_BIN_OR, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, lane, dxilConstI32(e->m, ~7u), 0u), sel, 0u);
    return;
  }
  unsigned k = (w >> 8) & 511u, n = k & 15u;
  if (k < 0x100u) {
    DxVal sh = dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, lane, dxilConstI32(e->m, 3u), 0u), dxilConstI32(e->m, 1u), 0u);
    DxVal sel = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, dxilConstI32(e->m, k), sh, 0u), dxilConstI32(e->m, 3u), 0u);
    *out_src_lane = dxilBinop(e->m, DX_TY_I32, DX_BIN_OR, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, lane, dxilConstI32(e->m, ~3u), 0u), sel, 0u);
  } else if (k < 0x110u) {
    *out_src_lane = dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, lane, dxilConstI32(e->m, n), 0u);
    DxVal l15 = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, lane, dxilConstI32(e->m, 15u), 0u);
    *out_in_bounds = dxilCmp(e->m, DX_ICMP_ULT, dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, l15, dxilConstI32(e->m, n), 0u), dxilConstI32(e->m, 16u));
  } else if (k < 0x120u) {
    *out_src_lane = dxilBinop(e->m, DX_TY_I32, DX_BIN_SUB, lane, dxilConstI32(e->m, n), 0u);
    DxVal l15 = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, lane, dxilConstI32(e->m, 15u), 0u);
    *out_in_bounds = dxilCmp(e->m, DX_ICMP_UGE, l15, dxilConstI32(e->m, n));
  } else if (k < 0x130u) {
    DxVal lo = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxilBinop(e->m, DX_TY_I32, DX_BIN_SUB, lane, dxilConstI32(e->m, n), 0u), dxilConstI32(e->m, 15u), 0u);
    *out_src_lane = dxilBinop(e->m, DX_TY_I32, DX_BIN_OR, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, lane, dxilConstI32(e->m, ~15u), 0u), lo, 0u);
  } else if (k == 0x140u || k == 0x141u) {
    *out_src_lane = dxilBinop(e->m, DX_TY_I32, DX_BIN_XOR, lane, dxilConstI32(e->m, k == 0x140u ? 15u : 7u), 0u);
  } else if (k >= 0x150u && k < 0x160u) {
    *out_src_lane = dxilBinop(e->m, DX_TY_I32, DX_BIN_OR, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, lane, dxilConstI32(e->m, ~15u), 0u), dxilConstI32(e->m, n), 0u);
  } else {
    DxVal lo = dxilBinop(e->m, DX_TY_I32, DX_BIN_XOR, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, lane, dxilConstI32(e->m, 15u), 0u), dxilConstI32(e->m, n), 0u);
    *out_src_lane = dxilBinop(e->m, DX_TY_I32, DX_BIN_OR, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, lane, dxilConstI32(e->m, ~15u), 0u), lo, 0u);
  }
}

// LEAN_QUAD: a DPP quad permutation that DXIL has a word for: every lane reads the same lane, or its neighbour across x, y or both.
// The four lanes of a pixel quad follow each other in the group (dxEmitDppLaneVal takes that for granted too).
static int dxLeanQuadHere(const DxEmit *e) {
  return e->is_pixel ? (dxLean() & LEAN_QUAD) != 0u : e->fn->c->p->stage == GPU_MESH && (dxLean() & LEAN_QUAD_MESH) != 0u;
}
static int dxLeanQuadPerm(unsigned k) {
  return k < 0x100u && (k == (k & 3u) * 0x55u || k == 0xb1u || k == 0x4eu || k == 0x1bu);
}
// ds_swizzle's mask mode, lane = ((lane & am) | om) ^ xm, as a quad permutation (the ground's tessellation: am 28, om the corner); 0x100 if it leaves the quad.
static unsigned dxQuadPermOfMasks(unsigned o) {
  unsigned am = o & 31u, om = (o >> 5) & 31u, xm = (o >> 10) & 31u, k = 0u;
  if ((am & 28u) != 28u || om > 3u || xm > 3u) return 0x100u;
  for (unsigned i = 0; i < 4u; i++) k |= (((i & am) | om) ^ xm) << (2u * i);
  return k;
}
static DxVal dxLeanQuadRead(DxEmit *e, DxVal x, unsigned k) {
  dxilAddSfi0(e->m, DX_SFI_WAVE_OPS);
  if (k == (k & 3u) * 0x55u) {
    DxVal a[3] = { dxilConstI32(e->m, DXOP_QUAD_READ_LANE), x, dxilConstI32(e->m, k & 3u) };
    return dxilCall(e->m, DX_FN_QUAD_READ_LANE_I32, a, 3u);
  }
  DxVal a[3] = { dxilConstI32(e->m, DXOP_QUAD_OP), x, dxilConstI8(e->m, k == 0xb1u ? 0u : k == 0x4eu ? 1u : 2u) };
  return dxilCall(e->m, DX_FN_QUAD_OP_I32, a, 3u);
}

// Is a lane of this group of four in the mask (keep 2, dxil_alone.h)?
static DxVal dxQuadAny(DxEmit *e, DxVal m) {
  DxVal q = dxilCast(e->m, DX_TY_I32, DX_CAST_ZEXT, m);
  q = dxilBinop(e->m, DX_TY_I32, DX_BIN_OR, q, dxLeanQuadRead(e, q, 0xb1u), 0u);
  q = dxilBinop(e->m, DX_TY_I32, DX_BIN_OR, q, dxLeanQuadRead(e, q, 0x4eu), 0u);
  return dxilCmp(e->m, DX_ICMP_NE, q, dxilConstI32(e->m, 0u));
}

static int dxEnsureLds(DxEmit *e) {
  if (e->lds_nwords > 0u) return 1;
  uint32_t nw = (e->fn->c->p->lds_bytes + 3u) / 4u;
  if (nw == 0u || nw > 8192u) { dxFail(e, "LDS size %u bytes", e->fn->c->p->lds_bytes); return 0; }
  if (dxilSetLdsWords(e->m, nw) != 0) { dxFail(e, "dxilSetLdsWords oom"); return 0; }
  e->lds_nwords = nw;
  return 1;
}

// The four bytes at address v + more lie in the program's group memory in every lane.
static int dxLdsInside(const DxEmit *e, V2Val v, uint32_t more) {
  return (dxLean() & LEAN_INSIDE) && (uint64_t)dxRange(e->fn, v).hi + more + 3u < (uint64_t)e->lds_nwords * 4u;
}

static DxVal dxLdsReadWordSafe(DxEmit *e, DxVal byte_addr, int inside) {
  DxVal wi = dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, byte_addr, dxilConstI32(e->m, 2u), 0u);
  if (inside) return dxilLdsLoad(e->m, wi);
  DxVal inb = dxilCmp(e->m, DX_ICMP_ULT, wi, dxilConstI32(e->m, e->lds_nwords));
  DxVal safe = dxilSelect(e->m, DX_TY_I32, inb, wi, dxilConstI32(e->m, 0u));
  DxVal v = dxilLdsLoad(e->m, safe);
  return dxilSelect(e->m, DX_TY_I32, inb, v, dxilConstI32(e->m, 0u));
}

static void dxEmitLdsOp(DxEmit *e, const V2Inst *in, uint32_t v2_bb) {
  const Inst *inst = &e->fn->c->op[in->aux0].i;
  const char *nm = inst->row->name;
  const V2Val *av = e->fn->args + in->arg_off;
  if (in->aux1 == 1u) {
    // ds_swizzle_b32 (wave shuffle, no LDS)
    unsigned o = instField(inst, 0, 16);
    DxVal mv = dxilSelect(e->m, DX_TY_I32, dxGetVal(e, av[1]), dxGetVal(e, av[0]), dxilConstI32(e->m, 0u));
    if (dxLeanQuadHere(e) && o >= 0x8000u && o < 0xc000u && dxLeanQuadPerm(o & 0xffu)) { e->vmap[in->dst] = dxLeanQuadRead(e, mv, o & 0xffu); return; }
    if (!e->is_pixel && dxLeanQuadHere(e) && o < 0x8000u && dxLeanQuadPerm(dxQuadPermOfMasks(o))) { e->vmap[in->dst] = dxLeanQuadRead(e, mv, dxQuadPermOfMasks(o)); return; }
    DxVal lane = dxGetLaneIdx(e);
    DxVal src_lane;
    if (o >= 0xc000u) {
      DxVal a = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, lane, dxilConstI32(e->m, o & 31u), 0u);
      DxVal b = dxilBinop(e->m, DX_TY_I32, ((o >> 10) & 1u) ? DX_BIN_SUB : DX_BIN_ADD, lane, dxilConstI32(e->m, (o >> 5) & 31u), 0u);
      DxVal c = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, b, dxilConstI32(e->m, 31u & ~(o & 31u)), 0u);
      src_lane = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxilBinop(e->m, DX_TY_I32, DX_BIN_OR, a, c, 0u), dxilConstI32(e->m, 31u), 0u);
    } else if (o & 0x8000u) {
      unsigned q = o & 0xffu;
      DxVal sh = dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, lane, dxilConstI32(e->m, 3u), 0u), dxilConstI32(e->m, 1u), 0u);
      DxVal ql = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, dxilConstI32(e->m, q), sh, 0u), dxilConstI32(e->m, 3u), 0u);
      src_lane = dxilBinop(e->m, DX_TY_I32, DX_BIN_OR, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, lane, dxilConstI32(e->m, ~3u), 0u), ql, 0u);
    } else {
      unsigned am = o & 31u, om = (o >> 5) & 31u, xm = (o >> 10) & 31u;
      DxVal t = dxilBinop(e->m, DX_TY_I32, DX_BIN_OR, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, lane, dxilConstI32(e->m, am), 0u), dxilConstI32(e->m, om), 0u);
      src_lane = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxilBinop(e->m, DX_TY_I32, DX_BIN_XOR, t, dxilConstI32(e->m, xm), 0u), dxilConstI32(e->m, 31u), 0u);
    }
    DxVal ra[3] = { dxilConstI32(e->m, DXOP_WAVE_READ_LANE), mv, src_lane };
    e->vmap[in->dst] = dxilCall(e->m, DX_FN_WAVE_READ_LANE_I32, ra, 3u);
    return;
  }
  if (in->aux1 == 2u) {
    // ds_bpermute_b32 (wave shuffle, no LDS)
    unsigned o = instField(inst, 0, 16);
    DxVal mv = dxilSelect(e->m, DX_TY_I32, dxGetVal(e, av[2]), dxGetVal(e, av[1]), dxilConstI32(e->m, 0u));
    DxVal addr = dxGetVal(e, av[0]);
    if (o) addr = dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, addr, dxilConstI32(e->m, o), 0u);
    DxVal sl = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, addr, dxilConstI32(e->m, 2u), 0u), dxilConstI32(e->m, 31u), 0u);
    DxVal ra[3] = { dxilConstI32(e->m, DXOP_WAVE_READ_LANE), mv, sl };
    e->vmap[in->dst] = dxilCall(e->m, DX_FN_WAVE_READ_LANE_I32, ra, 3u);
    return;
  }
  if (!dxEnsureLds(e)) return;
  unsigned o0 = instField(inst, 0, 8), o1 = instField(inst, 8, 8), off = instField(inst, 0, 16);
  const char *rest = nm + 3;
  int pair = !strncmp(rest, "read2", 5) || !strncmp(rest, "write2", 6);
  int st64 = (strstr(rest, "st64") != NULL);
  int wide = (strlen(rest) >= 2 && !strcmp(rest + strlen(rest) - 2, "64"));
  unsigned unit = (wide ? 8u : 4u) * (st64 ? 64u : 1u), w = wide ? 2u : 1u;
  V2Val exec_v = av[in->nargs - 1u];
  int exec_always = dxExecAlways(e, exec_v, v2_bb);
  DxVal base = dxGetVal(e, av[0]);

  if (!strncmp(rest, "read", 4)) {
    unsigned nres = (in->aux1 >> 12) & 0xfu;
    if (nres == 0u || nres > 4u) { dxFail(e, "LDS read nres=%u %s", nres, nm); return; }
    DxVal parts[4] = { DX_VAL_NONE, DX_VAL_NONE, DX_VAL_NONE, DX_VAL_NONE };
    if (strstr(rest, "_d16")) {
      // read_{u8,i8,u16}_d16[_hi]: args addr, dst's old value, exec. The 16-bit value (u8 zero-, i8 sign-extended) goes
      // into the low (_d16) or high (_d16_hi) half of the old value; the other half is kept. Out of range reads 0.
      if (in->nargs != 3u) { dxFail(e, "LDS d16 read nargs=%u %s", in->nargs, nm); return; }
      int is16 = (rest[6] == '1'), sgn = (rest[5] == 'i'), hi = (strstr(rest, "_hi") != NULL);
      DxVal t = off ? dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, base, dxilConstI32(e->m, off), 0u) : base;
      DxVal word = dxLdsReadWordSafe(e, t, dxLdsInside(e, av[0], off));
      DxVal sh = dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, t, dxilConstI32(e->m, is16 ? 2u : 3u), 0u), dxilConstI32(e->m, 3u), 0u);
      DxVal x = dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, word, sh, 0u);
      if (sgn) x = dxilBinop(e->m, DX_TY_I32, DX_BIN_ASHR, dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, x, dxilConstI32(e->m, 24u), 0u), dxilConstI32(e->m, 24u), 0u);
      x = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, x, dxilConstI32(e->m, (is16 || sgn) ? 0xffffu : 0xffu), 0u);
      DxVal old = dxGetVal(e, av[1]);
      DxVal r = hi ? dxilBinop(e->m, DX_TY_I32, DX_BIN_OR, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, old, dxilConstI32(e->m, 0xffffu), 0u),
                               dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, x, dxilConstI32(e->m, 16u), 0u), 0u)
                   : dxilBinop(e->m, DX_TY_I32, DX_BIN_OR, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, old, dxilConstI32(e->m, 0xffff0000u), 0u), x, 0u);
      parts[0] = exec_always ? r : dxilSelect(e->m, DX_TY_I32, dxGetVal(e, exec_v), r, old);
    } else if (!strcmp(rest, "read_u16") || !strcmp(rest, "read_i16") || !strcmp(rest, "read_u8") || !strcmp(rest, "read_i8")) {
      int is16 = (rest[6] == '1');
      int sgn  = (rest[5] == 'i');
      DxVal t = off ? dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, base, dxilConstI32(e->m, off), 0u) : base;
      DxVal word = dxLdsReadWordSafe(e, t, dxLdsInside(e, av[0], off));
      DxVal sh = dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, t, dxilConstI32(e->m, is16 ? 2u : 3u), 0u), dxilConstI32(e->m, 3u), 0u);
      DxVal x = dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, word, sh, 0u);
      if (sgn) {
        DxVal sc = dxilConstI32(e->m, is16 ? 16u : 24u);
        x = dxilBinop(e->m, DX_TY_I32, DX_BIN_ASHR, dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, x, sc, 0u), sc, 0u);
      } else {
        x = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, x, dxilConstI32(e->m, is16 ? 0xffffu : 0xffu), 0u);
      }
      parts[0] = exec_always ? x : dxilSelect(e->m, DX_TY_I32, dxGetVal(e, exec_v), x, dxilConstI32(e->m, 0u));
    } else {
      unsigned ri = 0u;
      for (unsigned pr = 0; pr < (pair ? 2u : 1u); pr++) {
        for (unsigned k = 0; k < w; k++) {
          uint32_t bo = (pair ? (pr ? o1 : o0) * unit : off) + 4u * k;
          DxVal t = bo ? dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, base, dxilConstI32(e->m, bo), 0u) : base;
          DxVal v = dxLdsReadWordSafe(e, t, dxLdsInside(e, av[0], bo));
          parts[ri++] = exec_always ? v : dxilSelect(e->m, DX_TY_I32, dxGetVal(e, exec_v), v, dxilConstI32(e->m, 0u));
        }
      }
    }
    dxSetMultiRes(e, in->dst, parts, (uint8_t)nres);
    return;
  }

  if (!strncmp(rest, "write", 5)) {
    uint32_t cont_bb = 0u;
    if (!exec_always) {
      uint32_t st_bb = dxilAddBlock(e->m);
      cont_bb = dxilAddBlock(e->m);
      dxilCondBr(e->m, dxGetVal(e, exec_v), st_bb, cont_bb);
      dxilSetBlock(e->m, st_bb);
    }
    if (!strcmp(rest, "write_b16") || !strcmp(rest, "write_b8") || !strcmp(rest, "write_b16_d16_hi") || !strcmp(rest, "write_b8_d16_hi")) {
      unsigned msk = (rest[7] == '1') ? 0xffffu : 0xffu, sm = (rest[7] == '1') ? 2u : 3u;
      DxVal data = dxGetVal(e, av[1]);
      if (strstr(rest, "_d16_hi")) data = dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, data, dxilConstI32(e->m, 16u), 0u);  // high half, same address
      DxVal t = off ? dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, base, dxilConstI32(e->m, off), 0u) : base;
      DxVal wi = dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, t, dxilConstI32(e->m, 2u), 0u);
      DxVal sh = dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, t, dxilConstI32(e->m, sm), 0u), dxilConstI32(e->m, 3u), 0u);
      DxVal clr = dxilBinop(e->m, DX_TY_I32, DX_BIN_XOR, dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, dxilConstI32(e->m, msk), sh, 0u), dxilConstI32(e->m, ~0u), 0u);
      DxVal ins = dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, data, dxilConstI32(e->m, msk), 0u), sh, 0u);
      DxVal inb = dxilCmp(e->m, DX_ICMP_ULT, wi, dxilConstI32(e->m, e->lds_nwords));
      uint32_t ok_bb = dxilAddBlock(e->m), end_bb = dxilAddBlock(e->m);
      dxilCondBr(e->m, inb, ok_bb, end_bb);
      dxilSetBlock(e->m, ok_bb);
      (void)dxilLdsAtomic(e->m, DX_RMW_AND, wi, clr);
      (void)dxilLdsAtomic(e->m, DX_RMW_OR, wi, ins);
      dxilBr(e->m, end_bb);
      dxilSetBlock(e->m, end_bb);
      e->blk_exit[v2_bb] = end_bb;
    } else {
      unsigned ai = 1u;
      for (unsigned pr = 0; pr < (pair ? 2u : 1u); pr++) {
        for (unsigned k = 0; k < w; k++) {
          uint32_t bo = (pair ? (pr ? o1 : o0) * unit : off) + 4u * k;
          DxVal t = bo ? dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, base, dxilConstI32(e->m, bo), 0u) : base;
          DxVal wi = dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, t, dxilConstI32(e->m, 2u), 0u);
          if (dxLdsInside(e, av[0], bo)) { dxilLdsStore(e->m, wi, dxGetVal(e, av[ai++])); continue; }
          DxVal inb = dxilCmp(e->m, DX_ICMP_ULT, wi, dxilConstI32(e->m, e->lds_nwords));
          uint32_t ok_bb = dxilAddBlock(e->m), end_bb = dxilAddBlock(e->m);
          dxilCondBr(e->m, inb, ok_bb, end_bb);
          dxilSetBlock(e->m, ok_bb);
          dxilLdsStore(e->m, wi, dxGetVal(e, av[ai++]));
          dxilBr(e->m, end_bb);
          dxilSetBlock(e->m, end_bb);
          e->blk_exit[v2_bb] = end_bb;
        }
      }
    }
    if (!exec_always) {
      dxilBr(e->m, cont_bb);
      dxilSetBlock(e->m, cont_bb);
      e->blk_exit[v2_bb] = cont_bb;
    }
    return;
  }

  // LDS atomics
  int is_cas = !strcmp(rest, "cmpst_rtn_b32") || !strcmp(rest, "cmpst_b32");
  uint32_t rmw = UINT32_MAX;
  if (!strcmp(rest, "add_u32") || !strcmp(rest, "add_rtn_u32")) rmw = DX_RMW_ADD;
  else if (!strcmp(rest, "sub_u32") || !strcmp(rest, "sub_rtn_u32")) rmw = DX_RMW_SUB;
  else if (!strcmp(rest, "min_i32") || !strcmp(rest, "min_rtn_i32")) rmw = DX_RMW_MIN;
  else if (!strcmp(rest, "max_i32") || !strcmp(rest, "max_rtn_i32")) rmw = DX_RMW_MAX;
  else if (!strcmp(rest, "min_u32") || !strcmp(rest, "min_rtn_u32")) rmw = DX_RMW_UMIN;
  else if (!strcmp(rest, "max_u32") || !strcmp(rest, "max_rtn_u32")) rmw = DX_RMW_UMAX;
  else if (!strcmp(rest, "and_b32") || !strcmp(rest, "and_rtn_b32")) rmw = DX_RMW_AND;
  else if (!strcmp(rest, "or_b32")  || !strcmp(rest, "or_rtn_b32"))  rmw = DX_RMW_OR;
  else if (!strcmp(rest, "xor_b32") || !strcmp(rest, "xor_rtn_b32")) rmw = DX_RMW_XOR;
  else if (!strcmp(rest, "wrxchg_rtn_b32")) rmw = DX_RMW_XCHG;
  else if (!is_cas) { dxFail(e, "LDS op unsupported %s", nm); return; }

  DxVal t = off ? dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, base, dxilConstI32(e->m, off), 0u) : base;
  DxVal wi = dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, t, dxilConstI32(e->m, 2u), 0u);
  const int inside = dxLdsInside(e, av[0], off);
  if (inside && exec_always) {
    DxVal r = is_cas ? dxilLdsCmpxchg(e->m, wi, dxGetVal(e, av[1]), dxGetVal(e, av[2])) : dxilLdsAtomic(e->m, rmw, wi, dxGetVal(e, av[1]));
    if (in->type != V2_T_VOID && in->dst < e->fn->nval) e->vmap[in->dst] = r;
    return;
  }
  DxVal cond = inside ? dxilConstI1(e->m, true) : dxilCmp(e->m, DX_ICMP_ULT, wi, dxilConstI32(e->m, e->lds_nwords));
  if (!exec_always) cond = dxilBinop(e->m, DX_TY_I1, DX_BIN_AND, dxGetVal(e, exec_v), cond, 0u);
  uint32_t pre_bb = dxilCurBlock(e->m);
  uint32_t op_bb = dxilAddBlock(e->m), cont_bb = dxilAddBlock(e->m);
  dxilCondBr(e->m, cond, op_bb, cont_bb);
  dxilSetBlock(e->m, op_bb);
  DxVal res = is_cas ? dxilLdsCmpxchg(e->m, wi, dxGetVal(e, av[1]), dxGetVal(e, av[2]))
                     : dxilLdsAtomic(e->m, rmw, wi, dxGetVal(e, av[1]));
  dxilBr(e->m, cont_bb);
  dxilSetBlock(e->m, cont_bb);
  e->blk_exit[v2_bb] = cont_bb;
  if (in->type != V2_T_VOID && in->dst < e->fn->nval) {
    DxVal phi = dxilPhi(e->m, DX_TY_I32);
    dxilPhiAdd(e->m, phi, res, op_bb);
    dxilPhiAdd(e->m, phi, dxilConstI32(e->m, 0u), pre_bb);
    e->vmap[in->dst] = phi;
  }
}

static uint32_t dxDimToMtlTy(uint8_t dim) {
  switch (dim) {
    case 0u: return 0u; // MTLTextureType1D
    case 1u: return 2u; // MTLTextureType2D
    case 2u: return 7u; // MTLTextureType3D
    case 3u: return 6u; // MTLTextureTypeCubeArray
    case 4u: return 1u; // MTLTextureType1DArray
    case 5u: return 3u; // MTLTextureType2DArray
    default: return 2u;
  }
}

static void dxEmitResolveViewDyn(DxEmit *e, const V2Inst *in) {
  const V2Val *av = e->fn->args + in->arg_off;
  DxVal c0 = dxilConstI32(e->m, 0u);
  DxVal w0 = dxGetVal(e, av[0]), w4 = dxGetVal(e, av[4]), w5 = dxGetVal(e, av[5]), w6 = dxGetVal(e, av[6]);
  DxVal nw4 = dxilBinop(e->m, DX_TY_I32, DX_BIN_XOR, w4, dxilConstI32(e->m, ~0u), 0u);
  DxVal chk = dxilBinop(e->m, DX_TY_I32, DX_BIN_OR,
                        dxilBinop(e->m, DX_TY_I32, DX_BIN_XOR, w0, dxilConstI32(e->m, 0x54230001u), 0u),
                        dxilBinop(e->m, DX_TY_I32, DX_BIN_XOR, w6, nw4, 0u), 0u);
  DxVal ours = dxilCmp(e->m, DX_ICMP_EQ, chk, c0);
  DxVal row = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, w4, dxilConstI32(e->m, 0xffffffu), 0u);
  DxVal in_rng = dxilBinop(e->m, DX_TY_I1, DX_BIN_AND, ours,
                           dxilBinop(e->m, DX_TY_I1, DX_BIN_AND, dxilCmp(e->m, DX_ICMP_NE, row, c0),
                                     dxilCmp(e->m, DX_ICMP_ULT, row, dxGetViewRows(e)), 0u), 0u);
  DxVal safe_row = dxilSelect(e->m, DX_TY_I32, in_rng, row, c0);
  // Load gpuViewRow.{word1, word3, levels, generation} at byte offset safe_row*32 + 16
  DxVal meta_off = dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD,
                             dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, safe_row, dxilConstI32(e->m, 5u), 0u),
                             dxilConstI32(e->m, 16u), 0u);
  DxVal mh = dxGetViewsMetaH(e);
  DxVal a[6] = { dxilConstI32(e->m, DXOP_RAW_BUF_LOAD), mh, meta_off, dxilConstUndef(e->m, DX_TY_I32),
                 dxilConstI8(e->m, 15u), dxilConstI32(e->m, 4u) };
  DxVal mret = dxilCall(e->m, DX_FN_RAW_BUF_LOAD_I32, a, 6u);
  DxVal word1 = dxilExtract(e->m, DX_TY_I32, mret, 0u);
  DxVal gen   = dxilExtract(e->m, DX_TY_I32, mret, 3u);
  DxVal valid = dxilBinop(e->m, DX_TY_I1, DX_BIN_AND, in_rng, dxilCmp(e->m, DX_ICMP_EQ, gen, w5), 0u);
  e->vmap[in->dst] = dxilSelect(e->m, DX_TY_I32, valid, row, c0);
  if (in->aux0) {
    // Compute vcls (0=float, 1=uint, 2=sint) from word1 (matches emit2.c:510-515)
    dxilAddSfi0(e->m, DX_SFI_INT64_OPS);
    DxVal f = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, word1, dxilConstI32(e->m, 20u), 0u), dxilConstI32(e->m, 0x1ffu), 0u);
    DxVal f1  = dxilBinop(e->m, DX_TY_I32, DX_BIN_SUB, f, dxilConstI32(e->m, 1u), 0u);
    DxVal sh0 = dxCallBinI32(e, DXOP_UMIN, f1, dxilConstI32(e->m, 63u));
    DxVal b0  = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND,
                          dxilCast(e->m, DX_TY_I32, DX_CAST_TRUNC,
                                   dxilBinop(e->m, DX_TY_I64, DX_BIN_LSHR, dxilConstI64(e->m, 0x5041010008140820ull),
                                             dxilCast(e->m, DX_TY_I64, DX_CAST_ZEXT, sh0), 0u)),
                          dxilConstI32(e->m, 3u), 0u);
    DxVal f69 = dxilBinop(e->m, DX_TY_I32, DX_BIN_SUB, f, dxilConstI32(e->m, 69u), 0u);
    DxVal sh1 = dxCallBinI32(e, DXOP_UMIN, f69, dxilConstI32(e->m, 7u));
    DxVal b1  = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, dxilConstI32(e->m, 0x92u), sh1, 0u), dxilConstI32(e->m, 3u), 0u);
    DxVal b   = dxilSelect(e->m, DX_TY_I32, dxilCmp(e->m, DX_ICMP_ULT, f1, dxilConstI32(e->m, 63u)), b0,
                           dxilSelect(e->m, DX_TY_I32, dxilCmp(e->m, DX_ICMP_ULT, f69, dxilConstI32(e->m, 8u)), b1, c0));
    DxVal vcls = dxilBinop(e->m, DX_TY_I32, DX_BIN_OR,
                           dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, b, dxilConstI32(e->m, 1u), 0u),
                           dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, b, dxilConstI32(e->m, 1u), 0u), dxilConstI32(e->m, 1u), 0u), 0u);
    e->v_view_cls[in->dst] = dxilSelect(e->m, DX_TY_I32, valid, vcls, c0);
  }
}

static void dxEmitResolveSampDyn(DxEmit *e, const V2Inst *in) {
  const V2Val *av = e->fn->args + in->arg_off;
  DxVal c0 = dxilConstI32(e->m, 0u), c1 = dxilConstI32(e->m, 1u), c2 = dxilConstI32(e->m, 2u), c3 = dxilConstI32(e->m, 3u);
  DxVal w0 = dxGetVal(e, av[0]), w1 = dxGetVal(e, av[1]), w2 = dxGetVal(e, av[2]), w3 = dxGetVal(e, av[3]);
  DxVal nw0 = dxilBinop(e->m, DX_TY_I32, DX_BIN_XOR, w0, dxilConstI32(e->m, ~0u), 0u);
  DxVal tag = dxilBinop(e->m, DX_TY_I32, DX_BIN_XOR, dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, w0, dxilConstI32(e->m, 24u), 0u), dxilConstI32(e->m, 0x5eu), 0u);
  DxVal chk = dxilBinop(e->m, DX_TY_I32, DX_BIN_OR, dxilBinop(e->m, DX_TY_I32, DX_BIN_OR, dxilBinop(e->m, DX_TY_I32, DX_BIN_XOR, w1, nw0, 0u), tag, 0u), w2, 0u);
  DxVal ours = dxilCmp(e->m, DX_ICMP_EQ, chk, c0);
  DxVal srow = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, w0, dxilConstI32(e->m, 0xffffffu), 0u);
  DxVal srows = dxGetSampRows(e);
  DxVal ok_ours = dxilBinop(e->m, DX_TY_I1, DX_BIN_AND, dxilCmp(e->m, DX_ICMP_NE, srow, c0), dxilCmp(e->m, DX_ICMP_ULT, srow, srows), 0u);
  DxVal ours_row = dxilSelect(e->m, DX_TY_I32, ok_ours, srow, c0);

  // Raw AMD S# fallback (matches images.metal:84-109 g_raw_sampler!)
  DxVal any_nz = dxilCmp(e->m, DX_ICMP_NE, dxilBinop(e->m, DX_TY_I32, DX_BIN_OR, dxilBinop(e->m, DX_TY_I32, DX_BIN_OR, w0, w1, 0u), dxilBinop(e->m, DX_TY_I32, DX_BIN_OR, w2, w3, 0u), 0u), c0);
  DxVal not_bad = dxilCmp(e->m, DX_ICMP_NE, w3, dxilConstI32(e->m, 0x53230001u));
  DxVal has_tbl = dxilCmp(e->m, DX_ICMP_UGE, srows, dxilConstI32(e->m, 512u));
  DxVal raw_ok = dxilBinop(e->m, DX_TY_I1, DX_BIN_AND, dxilBinop(e->m, DX_TY_I1, DX_BIN_AND, any_nz, not_bad, 0u), has_tbl, 0u);
  DxVal cx = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, w0, dxilConstI32(e->m, 7u), 0u);
  DxVal cy = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, w0, c3, 0u), dxilConstI32(e->m, 7u), 0u);
  DxVal ax = dxilSelect(e->m, DX_TY_I32, dxilCmp(e->m, DX_ICMP_ULE, cx, c1), cx, dxilSelect(e->m, DX_TY_I32, dxilCmp(e->m, DX_ICMP_EQ, cx, dxilConstI32(e->m, 6u)), c3, c2));
  DxVal ay = dxilSelect(e->m, DX_TY_I32, dxilCmp(e->m, DX_ICMP_ULE, cy, c1), cy, dxilSelect(e->m, DX_TY_I32, dxilCmp(e->m, DX_ICMP_EQ, cy, dxilConstI32(e->m, 6u)), c3, c2));
  DxVal cmpf = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, w0, dxilConstI32(e->m, 12u), 0u), dxilConstI32(e->m, 7u), 0u);
  DxVal mag = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, w2, dxilConstI32(e->m, 20u), 0u), c3, 0u);
  DxVal mn  = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, w2, dxilConstI32(e->m, 22u), 0u), c3, 0u);
  DxVal mip = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, w2, dxilConstI32(e->m, 26u), 0u), c3, 0u);
  DxVal bdr = dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, w3, dxilConstI32(e->m, 30u), 0u);
  DxVal lin = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxilBinop(e->m, DX_TY_I32, DX_BIN_OR, mag, mn, 0u), c1, 0u);
  DxVal is_bdr_a = dxilBinop(e->m, DX_TY_I1, DX_BIN_OR, dxilCmp(e->m, DX_ICMP_EQ, ax, c3), dxilCmp(e->m, DX_ICMP_EQ, ay, c3), 0u);
  DxVal aniso_flt = dxilCmp(e->m, DX_ICMP_NE, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxilBinop(e->m, DX_TY_I32, DX_BIN_OR, mn, mag, 0u), c2, 0u), c0);
  DxVal max_an = dxilCmp(e->m, DX_ICMP_NE, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, w0, dxilConstI32(e->m, 9u), 0u), dxilConstI32(e->m, 7u), 0u), c0);
  DxVal is_an = dxilBinop(e->m, DX_TY_I1, DX_BIN_AND, aniso_flt, max_an, 0u);
  DxVal mp = dxCallBinI32(e, DXOP_UMIN, mip, c2);
  // Default row 1..192
  DxVal t1 = dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, ax, c2, 0u), ay, 0u);
  DxVal t2 = dxilBinop(e->m, DX_TY_I32, DX_BIN_OR, dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, t1, c1, 0u), dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, mag, c1, 0u), 0u);
  DxVal t3 = dxilBinop(e->m, DX_TY_I32, DX_BIN_OR, dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, t2, c1, 0u), dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, mn, c1, 0u), 0u);
  DxVal r_def = dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, c1, dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, dxilBinop(e->m, DX_TY_I32, DX_BIN_MUL, t3, c3, 0u), mp, 0u), 0u);
  // Aniso trilinear 193..208
  DxVal r_ani = dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, dxilConstI32(e->m, 193u), t1, 0u);
  DxVal use_ani = dxilBinop(e->m, DX_TY_I1, DX_BIN_AND, is_an, dxilCmp(e->m, DX_ICMP_EQ, mip, c2), 0u);
  DxVal r_raw = dxilSelect(e->m, DX_TY_I32, use_ani, r_ani, r_def);
  // Border 257..272
  DxVal bdr12 = dxilBinop(e->m, DX_TY_I1, DX_BIN_OR, dxilCmp(e->m, DX_ICMP_EQ, bdr, c1), dxilCmp(e->m, DX_ICMP_EQ, bdr, c2), 0u);
  DxVal ml_b = dxilSelect(e->m, DX_TY_I32, dxilCmp(e->m, DX_ICMP_EQ, mip, c2), c1, c0);
  DxVal an_b = dxilSelect(e->m, DX_TY_I32, is_an, c1, c0);
  DxVal r_bdr = dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, dxilConstI32(e->m, 257u),
                          dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD,
                                    dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, dxilBinop(e->m, DX_TY_I32, DX_BIN_SUB, bdr, c1, 0u), c3, 0u),
                                    dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, lin, c2, 0u),
                                              dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, ml_b, c1, 0u), an_b, 0u), 0u), 0u), 0u);
  r_raw = dxilSelect(e->m, DX_TY_I32, dxilBinop(e->m, DX_TY_I1, DX_BIN_AND, is_bdr_a, bdr12, 0u), r_bdr, r_raw);
  // Comparison sampler 209..256 (when in->aux0 is_cmp)
  if (in->aux0) {
    DxVal cmode = dxilSelect(e->m, DX_TY_I32, is_bdr_a, dxilSelect(e->m, DX_TY_I32, dxilCmp(e->m, DX_ICMP_EQ, bdr, c2), c2, c1), c0);
    DxVal r_cmp = dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, dxilConstI32(e->m, 209u),
                            dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, dxilBinop(e->m, DX_TY_I32, DX_BIN_MUL, cmpf, dxilConstI32(e->m, 6u), 0u),
                                      dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, dxilBinop(e->m, DX_TY_I32, DX_BIN_MUL, lin, c3, 0u), cmode, 0u), 0u), 0u);
    r_raw = dxilSelect(e->m, DX_TY_I32, dxilCmp(e->m, DX_ICMP_NE, cmpf, c0), r_cmp, r_raw);
  }
  DxVal raw_row = dxilSelect(e->m, DX_TY_I32, raw_ok, r_raw, c0);
  e->vmap[in->dst] = dxilSelect(e->m, DX_TY_I32, ours, ours_row, raw_row);
}

static DxVal dxGetDynViewHandle(DxEmit *e, DxVal row, uint8_t bind_kind, uint8_t dim, uint8_t comp_cls, int non_unif) {
  DxVal idx;
  if (bind_kind == DX_BIND_UAV) {
    idx = dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, dxGetViewRows(e), row, 0u);
  } else {
    uint32_t d_off = dxDimToMtlTy(dim) * 3u + (comp_cls < 3u ? comp_cls : 0u);
    DxVal dum = d_off ? dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, dxGetDummyBase(e), dxilConstI32(e->m, d_off), 0u) : dxGetDummyBase(e);
    idx = dxilSelect(e->m, DX_TY_I32, dxilCmp(e->m, DX_ICMP_NE, row, dxilConstI32(e->m, 0u)), row, dum);
  }
  DxVal ch_args[4] = { dxilConstI32(e->m, DXOP_CREATE_HANDLE_HEAP), idx, dxilConstI1(e->m, false), dxilConstI1(e->m, non_unif != 0) };
  DxVal h = dxilCall(e->m, DX_FN_CREATE_HANDLE_HEAP, ch_args, 4u);
  DxVal ah_args[3] = { dxilConstI32(e->m, DXOP_ANNOTATE_HANDLE), h, dxilConstResProps(e->m, dxResPropsKind(bind_kind, dim), dxClsToDxct(comp_cls)) };
  return dxilCall(e->m, DX_FN_ANNOTATE_HANDLE, ah_args, 3u);
}

static DxVal dxGetDynSampHandle(DxEmit *e, DxVal srow, int is_cmp, int non_unif) {
  dxilAddSfi0(e->m, DX_SFI_SAMP_HEAP_INDEXING);
  DxVal idx = is_cmp ? dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, dxGetSampRows(e), srow, 0u) : srow;
  DxVal ch_args[4] = { dxilConstI32(e->m, DXOP_CREATE_HANDLE_HEAP), idx, dxilConstI1(e->m, true), dxilConstI1(e->m, non_unif != 0) };
  DxVal h = dxilCall(e->m, DX_FN_CREATE_HANDLE_HEAP, ch_args, 4u);
  DxVal ah_args[3] = { dxilConstI32(e->m, DXOP_ANNOTATE_HANDLE), h, dxilConstResProps(e->m, DXRK_SAMPLER | (is_cmp ? DXRK_F_CMP_SAMP : 0u), 0u) };
  return dxilCall(e->m, DX_FN_ANNOTATE_HANDLE, ah_args, 3u);
}

static DxVal dxNegF32(DxEmit *e, DxVal f) {
  return dxAsF32(e, dxilBinop(e->m, DX_TY_I32, DX_BIN_XOR, dxFromF32(e, f), dxilConstI32(e->m, 0x80000000u), 0u));
}

// Exact AMD g_face(f, u, v, m) from images.metal:159-161
static void dxCubeFace(DxEmit *e, DxVal face, DxVal u, DxVal v, DxVal m, DxVal *ox, DxVal *oy, DxVal *oz) {
  DxVal nu = dxNegF32(e, u), nv = dxNegF32(e, v), nm = dxNegF32(e, m);
  DxVal is0 = dxilCmp(e->m, DX_ICMP_EQ, face, dxilConstI32(e->m, 0u));
  DxVal is1 = dxilCmp(e->m, DX_ICMP_EQ, face, dxilConstI32(e->m, 1u));
  DxVal is2 = dxilCmp(e->m, DX_ICMP_EQ, face, dxilConstI32(e->m, 2u));
  DxVal is3 = dxilCmp(e->m, DX_ICMP_EQ, face, dxilConstI32(e->m, 3u));
  DxVal is4 = dxilCmp(e->m, DX_ICMP_EQ, face, dxilConstI32(e->m, 4u));
  // face 0:(m,-v,-u), 1:(-m,-v,u), 2:(u,m,v), 3:(u,-m,-v), 4:(u,-v,m), 5:(-u,-v,-m)
  *ox = dxilSelect(e->m, DX_TY_FLOAT, is0, m, dxilSelect(e->m, DX_TY_FLOAT, is1, nm,
        dxilSelect(e->m, DX_TY_FLOAT, is2, u, dxilSelect(e->m, DX_TY_FLOAT, is3, u,
        dxilSelect(e->m, DX_TY_FLOAT, is4, u, nu)))));
  *oy = dxilSelect(e->m, DX_TY_FLOAT, is2, m, dxilSelect(e->m, DX_TY_FLOAT, is3, nm, nv));
  *oz = dxilSelect(e->m, DX_TY_FLOAT, is0, nu, dxilSelect(e->m, DX_TY_FLOAT, is1, u,
        dxilSelect(e->m, DX_TY_FLOAT, is2, v, dxilSelect(e->m, DX_TY_FLOAT, is3, nv,
        dxilSelect(e->m, DX_TY_FLOAT, is4, m, nm)))));
}

static uint8_t dxResolveViewCls(DxEmit *e, V2Val view_v, uint8_t bind_kind, uint8_t dim, uint8_t default_cls) {
  if (view_v >= e->fn->nval) return default_cls;
  uint32_t v_bp = e->v_bp_slot[view_v];
  if (v_bp == DX_SLOT_DYN) return default_cls;
  if (v_bp < 0xfffffffeu) {
    uint16_t ruw = (v_bp == 0xfffeu) ? e->v_raw_uw[view_v] : 0xffffu;
    uint32_t roff = (v_bp == 0xfffeu) ? e->v_raw_off[view_v] : 0u;
    uint32_t idx = dxAllocResIdxEx(e, (uint16_t)v_bp, ruw, roff, bind_kind, dim, default_cls);
    return (idx < e->abi->n_res_heap) ? e->abi->res_heap[idx].comp_ty : default_cls;
  }
  if (v_bp == 0xfffffffeu && e->v_phi_inst[view_v] < e->fn->ninst) {
    const V2Inst *ph = &e->fn->insts[e->v_phi_inst[view_v]];
    uint8_t cls = default_cls;
    int got_override = 0;
    for (uint32_t k = 0; k < ph->nargs; k++) {
      uint16_t kuw = 0xffffu; uint32_t kboff = 0u;
      uint32_t sk = dxFindBpSlotOrRawForSmem(e, e->fn->args[ph->arg_off + k], BIND_OP_VIEW, &kuw, &kboff);
      if (sk != UINT32_MAX) {
        uint32_t idx = dxAllocResIdxEx(e, (uint16_t)sk, kuw, kboff, bind_kind, dim, default_cls);
        if (!got_override && e->vp && idx < 64u &&
            (((e->vp->msc_uint_mask | e->vp->msc_sint_mask | e->vp->msc_float_mask) >> idx) & 1ull)) {
          cls = e->abi->res_heap[idx].comp_ty;
          got_override = 1;
        }
      }
    }
    return cls;
  }
  return default_cls;
}

static DxVal dxGetSlotPhi(DxEmit *e, uint32_t piid, uint8_t bind_kind, uint8_t dim, uint8_t comp_cls, DxVal *out_vcls) {
  for (uint32_t i = 0; i < e->n_slot_phis; i++) {
    if (e->slot_phis[i].v2_phi_inst == piid && e->slot_phis[i].bind_kind == bind_kind &&
        e->slot_phis[i].dim == dim && e->slot_phis[i].comp_cls == comp_cls) {
      if (out_vcls) *out_vcls = e->slot_phis[i].vcls_phi;
      return e->slot_phis[i].phi_val;
    }
  }
  if (e->n_slot_phis >= 64u) { dxFail(e, "slot_phis overflow"); return DX_VAL_NONE; }
  const V2Inst *ph = &e->fn->insts[piid];
  uint32_t saved_bb = dxilCurBlock(e->m);
  dxilSetBlock(e->m, e->blk_entry[ph->block]);
  DxVal phi_idx = dxilPhi(e->m, DX_TY_I32);
  DxVal vcls_phi = (comp_cls == 3u) ? dxilPhi(e->m, DX_TY_I32) : DX_VAL_NONE;
  dxilSetBlock(e->m, saved_bb);
  e->slot_phis[e->n_slot_phis++] = (typeof(e->slot_phis[0])){
    .phi_val = phi_idx, .vcls_phi = vcls_phi, .v2_phi_inst = piid,
    .bind_kind = bind_kind, .dim = dim, .comp_cls = comp_cls
  };
  if (out_vcls) *out_vcls = vcls_phi;
  return phi_idx;
}

static DxVal dxGetViewHandle(DxEmit *e, V2Val view_v, uint8_t bind_kind, uint8_t dim, uint8_t comp_cls) {
  if (view_v >= e->fn->nval) { dxFail(e, "IMG bad view_v"); return DX_VAL_NONE; }
  uint32_t v_bp = e->v_bp_slot[view_v];
  if (v_bp == DX_SLOT_DYN) {
    int non_unif = (e->fn->def_inst[view_v] < e->fn->ninst && e->fn->insts[e->fn->def_inst[view_v]].uni < V2_UNI_SIMD32);
    return dxGetDynViewHandle(e, dxGetVal(e, view_v), bind_kind, dim, comp_cls, non_unif);
  }
  if (v_bp == 0xfffeu) return dxGetResHandleEx(e, 0xfffeu, e->v_raw_uw[view_v], e->v_raw_off[view_v], bind_kind, dim, comp_cls);
  if (v_bp < 0xfffffffeu) return dxGetResHandle(e, (uint16_t)v_bp, bind_kind, dim, comp_cls);
  if (v_bp == 0xfffffffeu && e->v_phi_inst[view_v] < e->fn->ninst) {
    DxVal phi_idx = dxGetSlotPhi(e, e->v_phi_inst[view_v], bind_kind, dim, comp_cls, NULL);
    if (e->failed) return DX_VAL_NONE;
    return dxGetStaticDynIdxTypedHandle(e, phi_idx, bind_kind, dim, comp_cls);
  }
  dxFail(e, "IMG unresolved view");
  return DX_VAL_NONE;
}

static DxVal dxImgCo(DxEmit *e, uint32_t addr_base, unsigned base, unsigned k, unsigned a16, int is_float) {
  if (!a16) {
    DxVal v = dxGetVal(e, e->fn->args[addr_base + base + k]);
    return is_float ? dxAsF32(e, v) : v;
  }
  DxVal w = dxGetVal(e, e->fn->args[addr_base + base + k / 2u]);
  if (k & 1u) w = dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, w, dxilConstI32(e->m, 16u), 0u);
  w = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, w, dxilConstI32(e->m, 0xffffu), 0u);
  if (is_float) {
    if (e->native_f16) return dxF16ToF32(e, w);
    DxVal fa[2] = { dxilConstI32(e->m, DXOP_F16_TO_F32), w };
    return dxilCall(e->m, DX_FN_F16_TO_F32, fa, 2u);
  }
  return w;
}

// The legacy conversion truncates and clamps overflow. D16 samples use
// the same round-to-nearest conversion as Metal half(float).
static DxVal dxSampleHalf(DxEmit *e, DxVal bits) {
  dxilAddSfi0(e->m, DX_SFI_NATIVE_16BIT);
  DxVal h = dxilCast(e->m, DX_TY_HALF, DX_CAST_FPTRUNC, dxAsF32(e, bits));
  DxVal u = dxilCast(e->m, DX_TY_I16, DX_CAST_BITCAST, h);
  return dxilCast(e->m, DX_TY_I32, DX_CAST_ZEXT, u);
}

// Pack in dmask order. A missing odd half retains its original register bits.
static uint8_t dxPackImage16(DxEmit *e, const V2Inst *in, DxVal *parts, uint8_t n, DxVal cls) {
  DxilMod *m = e->m;
  DxVal keep = (in->aux1 & 0x200u) ? dxGetVal(e, e->fn->args[in->arg_off + in->nargs - 2u]) : dxilConstI32(m, 0);
  for (unsigned i = 0; i < n; ++i) {
    DxVal h = dxSampleHalf(e, parts[i]);
    if (cls != DX_VAL_NONE) {
      DxVal lo = dxilBinop(m, DX_TY_I32, DX_BIN_AND, parts[i], dxilConstI32(m, 65535), 0);
      h = dxilSelect(m, DX_TY_I32, dxilCmp(m, DX_ICMP_EQ, cls, dxilConstI32(m, 0)), h, lo);
    }
    parts[i] = h;
  }
  for (unsigned i = 0; i < n; i += 2) {
    DxVal hi = i + 1 < n ? dxilBinop(m, DX_TY_I32, DX_BIN_SHL, parts[i+1], dxilConstI32(m, 16), 0)
                         : dxilBinop(m, DX_TY_I32, DX_BIN_AND, keep, dxilConstI32(m, 0xffff0000u), 0);
    parts[i/2] = dxilBinop(m, DX_TY_I32, DX_BIN_OR, parts[i], hi, 0);
  }
  return (n+1)/2;
}

// g_gather (compile/images.metal) in DXIL, which has no gather at a level: the four texels around u, v of level round(lod), each read at its own centre, in the order of a gather.
static void dxGatherAt(DxEmit *e, DxVal h, DxVal sh, DxVal u, DxVal v, DxVal lod, DxVal ox, DxVal oy, unsigned dmask, DxVal out[4]) {
  DxilMod *m = e->m;
  const DxVal zero = dxilConstF32(m, 0.0f), one = dxilConstF32(m, 1.0f), half = dxilConstF32(m, 0.5f), und = dxilConstUndef(m, DX_TY_FLOAT), iund = dxilConstUndef(m, DX_TY_I32);
  DxVal da[3] = { dxilConstI32(m, DXOP_GET_DIMS), h, dxilConstI32(m, 0u) };
  const DxVal levels = dxilExtract(m, DX_TY_I32, dxilCall(m, DX_FN_GET_DIMS, da, 3u), 3u);
  const DxVal last = dxilCast(m, DX_TY_FLOAT, DX_CAST_UITOFP, dxilBinop(m, DX_TY_I32, DX_BIN_SUB, levels, dxilConstI32(m, 1u), 0u));
  const DxVal l = dxilCast(m, DX_TY_I32, DX_CAST_FPTOUI, dxCallBinF32(e, DXOP_FMIN, dxCallBinF32(e, DXOP_FMAX, dxCallUnaryF32(e, DXOP_ROUND_NE, lod), zero), last));
  da[2] = l;
  const DxVal size = dxilCall(m, DX_FN_GET_DIMS, da, 3u), lf = dxilCast(m, DX_TY_FLOAT, DX_CAST_UITOFP, l), at[2] = { u, v }, off[2] = { ox, oy };
  DxVal near[2], far[2];
  for (unsigned k = 0; k < 2u; k++) {
    const DxVal n = dxilCast(m, DX_TY_FLOAT, DX_CAST_UITOFP, dxilExtract(m, DX_TY_I32, size, k)), inv = dxilBinop(m, DX_TY_FLOAT, DX_BIN_SDIV /* fdiv */, one, n, 0u);
    DxVal base = dxCallUnaryF32(e, DXOP_ROUND_NI, dxilBinop(m, DX_TY_FLOAT, DX_BIN_SUB, dxilBinop(m, DX_TY_FLOAT, DX_BIN_MUL, at[k], n, 0u), half, 0u));
    if (ox != DX_VAL_NONE) base = dxilBinop(m, DX_TY_FLOAT, DX_BIN_ADD, base, dxilCast(m, DX_TY_FLOAT, DX_CAST_SITOFP, off[k]), 0u);
    base = dxilBinop(m, DX_TY_FLOAT, DX_BIN_ADD, base, half, 0u);
    near[k] = dxilBinop(m, DX_TY_FLOAT, DX_BIN_MUL, base, inv, 0u);
    far[k] = dxilBinop(m, DX_TY_FLOAT, DX_BIN_MUL, dxilBinop(m, DX_TY_FLOAT, DX_BIN_ADD, base, one, 0u), inv, 0u);
  }
  const unsigned ch = (dmask & 1u) ? 0u : (dmask & 2u) ? 1u : (dmask & 4u) ? 2u : 3u;
  const DxVal place[4][2] = { { near[0], far[1] }, { far[0], far[1] }, { far[0], near[1] }, { near[0], near[1] } };
  for (unsigned k = 0; k < 4u; k++) {
    DxVal sa[11] = { dxilConstI32(m, DXOP_SAMPLE_LEVEL), h, sh, place[k][0], place[k][1], und, und, iund, iund, iund, lf };
    out[k] = dxFromF32(e, dxilExtract(m, DX_TY_FLOAT, dxilCall(m, DX_FN_SAMPLE_LEVEL_F32, sa, 11u), ch));
  }
}

// The stand-in for a missing picture (xn_stand_in.h) is one texel of zeros. A sampler whose numbers stand in the program reads +0 from it in all four channels, wherever it looks, if what it finds outside
// the picture is transparent too (an opaque edge has alpha 1). Only for samplers the layer can make from these numbers (msc_make_const_sampler, exec_metal.m: the same conditions).
int dxStandInZeroPlant;   // tests: 1 forgets the colour outside, 2 the rest, 3 is always no
static int dxStandInZero(const uint32_t w[4]) {
  if (dxStandInZeroPlant == 3) return 0;
  if (dxStandInZeroPlant == 1) return 1;
  for (unsigned k = 0; k < 3u; k++) { const uint32_t m = (w[0] >> (3u * k)) & 7u; if (m > 3u && m != 6u) return dxStandInZeroPlant == 2; }
  if (((w[0] >> 15) & 1u) || ((w[0] >> 20) & 1u) || (w[0] >> 31) || ((w[0] >> 28) & 7u) || ((w[0] >> 9) & 7u) > 4u || ((w[2] >> 14) & 63u) || ((w[2] >> 26) & 3u) == 3u) return dxStandInZeroPlant == 2;
  return w[3] >> 30 == 0u;
}
static void dxEmitImgOp(DxEmit *e, const V2Inst *in, uint32_t iid, uint32_t v2_bb) {
  const C *c = e->fn->c;
  const Inst *inst = &c->op[in->aux0].i;
  const char *nm = inst->row->name;
  unsigned dim = instField(inst, 3, 3), dmask = instField(inst, 8, 4);
  unsigned a16 = instField(inst, 62, 1), d16 = instField(inst, 63, 1);
  int is_store = !strcmp(nm, "image_store");
  int is_load = !strcmp(nm, "image_load") || !strcmp(nm, "image_load_mip");
  int is_sample = !strncmp(nm, "image_sample", 12);
  int is_gather = !strncmp(nm, "image_gather4", 13);
  // DXIL textureGather has no LOD operand. Only the level-zero forms
  // match it. In particular, leave explicit levels (with or without an
  // offset) to MSL's mip-sized, four-tap g_gather.
  const int four = (dxLean() & LEAN_GATHER) && c->p->stage == GPU_COMPUTE && dim == 1u && !d16 && dmask && !(dmask & (dmask - 1u)) && (!strcmp(nm, "image_gather4_l") || !strcmp(nm, "image_gather4_l_o"));
  if (four) { is_gather = 0; is_sample = 1; }
  if (is_gather && strcmp(nm, "image_gather4_lz") && strcmp(nm, "image_gather4_lz_o")) {
    dxFail(e, "IMG unsupported gather LOD %s", nm);
    return;
  }
  int is_resinfo = !strcmp(nm, "image_get_resinfo");
  int is_lod = !strcmp(nm, "image_get_lod");
  int mesh_d16_1d = dim == 0u && c->p->stage == GPU_MESH && !strcmp(nm, "image_load");
  // Both routes read 32-bit floats and round to nearest half (dxPackImage16; e2EmitImgPack in emit2.c), so a pixel's read needs nothing of its own here.
  int pixel_half = d16 && e->is_pixel && (dxLean() & LEAN_HALF) && ((is_sample && !strstr(nm, "_c")) || (is_load && dim == 1u));
  // The same for a compute program that asks for it: a sample of a flat picture with any level but a comparison.
  int compute_half = d16 && c->p->stage == GPU_COMPUTE && (dxLean() & LEAN_ROUNDS) && dim == 1u && is_sample && !strstr(nm, "_c");
  if ((d16 && !pixel_half && !compute_half && ((dim != 1u && !mesh_d16_1d) || e->is_pixel || !c->fastMath ||
               (strcmp(nm, "image_sample_lz") && strcmp(nm, "image_load")))) ||
      dim >= 6u || (dim == 3u && (is_store || is_load)) || (is_lod && !e->is_pixel)) {
    dxFail(e, "IMG unsupported flags %s dim=%u a16=%u d16=%u", nm, dim, a16, d16);
    return;
  }
  int has_samp = (in->aux1 & 0x100u) != 0u;
  unsigned naddr = in->aux1 & 0xffu;
  unsigned ncoord = (dim == 0u) ? 1u : (dim == 1u || dim == 4u) ? 2u : 3u;
  V2Val view_v = e->fn->args[in->arg_off];
  V2Val samp_v = has_samp ? e->fn->args[in->arg_off + 1u] : V2_VAL_NONE;
  uint32_t addr_base = in->arg_off + (has_samp ? 2u : 1u);
  V2Val exec_v = e->fn->args[in->arg_off + in->nargs - 1u];

  uint32_t v_bp = (view_v < e->fn->nval) ? e->v_bp_slot[view_v] : UINT32_MAX;
  if (v_bp == UINT32_MAX) { dxFail(e, "IMG unresolved view %s", nm); return; }
  int is_dyn_view = (v_bp == DX_SLOT_DYN);
  int dyn_non_unif = is_dyn_view && (e->fn->def_inst[view_v] < e->fn->ninst && e->fn->insts[e->fn->def_inst[view_v]].uni < V2_UNI_SIMD32);

  DxVal u32_undef = dxilConstUndef(e->m, DX_TY_I32);
  DxVal f32_undef = dxilConstUndef(e->m, DX_TY_FLOAT);

  uint8_t view_cls = 0u;
  if (!is_dyn_view) {
    if (v_bp < e->bp->nslots && e->slot_comp_cls) {
      view_cls = e->slot_comp_cls[v_bp];
    } else if (v_bp == 0xfffeu && e->inst_comp_cls) {
      view_cls = e->inst_comp_cls[iid];
    } else if (v_bp == 0xfffffffeu && e->v_phi_inst[view_v] < e->fn->ninst && e->slot_comp_cls) {
      const V2Inst *ph = &e->fn->insts[e->v_phi_inst[view_v]];
      for (uint32_t k = 0; k < ph->nargs; k++) {
        uint32_t sk = dxFindBpSlotForSmem(e, e->fn->args[ph->arg_off + k], BIND_OP_VIEW);
        if (sk < e->bp->nslots && e->slot_comp_cls[sk] != 0u) { view_cls = e->slot_comp_cls[sk]; break; }
      }
    }
  }
  if (e->vp && e->vp->specialize == VARIANT_MSC_SLOT_CLASSES && v_bp < VARIANT_MAX_SLOTS &&
      (is_sample || is_lod || (is_gather && strstr(nm, "_c"))) &&
      (vproofBit(e->vp->uint_view_mask, v_bp) || vproofBit(e->vp->sint_view_mask, v_bp))) {
    dxFail(e, "integer view used in floating sample"); return;
  }
  if (is_sample || is_lod) view_cls = 0u;

  int is_umin = !strcmp(nm, "image_atomic_umin");
  int is_or = !strcmp(nm, "image_atomic_or");
  int is_add = !strcmp(nm, "image_atomic_add");
  // The 3D path requires full-width xyz, one 32-bit operand and no return.
  // Keep the 2D eligibility rules separate, including packed coordinates.
  int volume = dim == 2u && e->fn->wave64 && naddr == 3u && !a16 && !d16 &&
               dmask == 1u && in->type == V2_T_VOID &&
               ((is_or && c->p->stage == GPU_PIXEL) || (is_add && c->p->stage == GPU_COMPUTE));
  int lane_min = is_umin && c->p->stage == GPU_COMPUTE && in->type == V2_T_VOID && dmask == 1u && !a16;
  if (V2_IMG_IS_ATOM64(nm, in->aux1)) {
    // R86-26: 64-bit image atomic (R86-20b-1 V2_IMG_ATOM64: args view, addr..., lo, hi, exec) as a void
    // dx.op.atomicBinOp.i64 on RWTexture2D<uint64_t>. MSC 4.0.4 lowers exactly this (result unused) to
    // air.atomic_{max,min}_explicit_texture_2d.u.v4i64 (R86-20b-1 T3b); the returning form it refuses, and so does
    // this arm (the stage then runs legacy, where 2875's glc form is refused / opt-in approximated). The static UAV is
    // a DX_ATOM_U64 entry: exec binds it only to an RG32Uint view over RG32Uint + ShaderAtomic storage (Apple9).
    if (in->type != V2_T_VOID || dim != 1u || (!is_umin && strcmp(nm, "image_atomic_umax"))) {
      dxFail(e, "img atomic64 %s dim=%u ret=%u", nm, dim, in->type != V2_T_VOID ? 1u : 0u); return;
    }
    if (is_dyn_view || has_samp || v_bp >= e->bp->nslots) { dxFail(e, "img atomic64 dynamic view"); return; }
    if (dmask != 3u || d16 || naddr != (a16 ? 1u : 2u) || in->nargs != (addr_base - in->arg_off) + naddr + 3u) {
      dxFail(e, "img atomic64 shape dmask=%x naddr=%u a16=%u d16=%u nargs=%u", dmask, naddr, a16, d16, in->nargs);
      return;
    }
    e->alloc_atom64 = 1;
    const uint32_t n0 = e->abi->n_res_heap;
    uint32_t idx = dxAllocResIdxEx(e, (uint16_t)v_bp, 0xffffu, 0u, DX_BIND_UAV, dim, 1);
    e->alloc_atom64 = 0;
    if (idx == UINT32_MAX) return;
    DxilResEntry *re = &e->abi->res_heap[idx];
    // A new entry, or one this arm made (atomic_u32 already DX_ATOM_U64; dxAllocResIdxEx refused any other reuse).
    if (idx < n0 && re->atomic_u32 != DX_ATOM_U64) { dxFail(e, "img atomic64 shared view"); return; }
    if (re->comp_ty != 1u) { dxFail(e, "img atomic64 view class %u", re->comp_ty); return; }
    re->atomic_u32 = DX_ATOM_U64;
    DxilMod *m = e->m;
    dxilAddSfi0(m, DX_SFI_INT64_OPS | DX_SFI_ATOMIC_INT64_TYPED);
    DxVal hidx = e->uses_global_heap ? dxilBinop(m, DX_TY_I32, DX_BIN_ADD, dxGetStaticResBase(e), dxilConstI32(m, idx), 0u)
                                     : dxilConstI32(m, idx);
    DxVal ch[4] = {dxilConstI32(m, DXOP_CREATE_HANDLE_HEAP), hidx, dxilConstI1(m, false), dxilConstI1(m, false)};
    DxVal h0 = dxilCall(m, DX_FN_CREATE_HANDLE_HEAP, ch, 4u);
    // RWTexture2D<uint64_t>: kind Texture2D | UAV, element U64 x 1 (the T3b module's exact properties).
    DxVal ah[3] = {dxilConstI32(m, DXOP_ANNOTATE_HANDLE), h0,
                   dxilConstResProps(m, dxResPropsKind(DX_BIND_UAV, (uint8_t)dim), DXCT_U64 | (1u << 8))};
    DxVal h = dxilCall(m, DX_FN_ANNOTATE_HANDLE, ah, 3u);
    DxVal x = dxImgCo(e, addr_base, 0u, 0u, a16, 0), y = dxImgCo(e, addr_base, 0u, 1u, a16, 0);
    DxVal lo = dxGetVal(e, e->fn->args[addr_base + naddr]);
    DxVal hi = dxGetVal(e, e->fn->args[addr_base + naddr + 1u]);
    // (uint64_t(hi) << 32) | uint64_t(lo): R = lo, G = hi (the legacy ulong4 packing).
    DxVal v64 = dxilBinop(m, DX_TY_I64, DX_BIN_OR,
                          dxilBinop(m, DX_TY_I64, DX_BIN_SHL, dxilCast(m, DX_TY_I64, DX_CAST_ZEXT, hi), dxilConstI64(m, 32u), 0),
                          dxilCast(m, DX_TY_I64, DX_CAST_ZEXT, lo), 0);
    // Bounds as the 32-bit path (explicit level zero), and the lane's EXEC.
    DxVal da[] = {dxilConstI32(m, DXOP_GET_DIMS), h, dxilConstI32(m, 0)};
    DxVal dims = dxilCall(m, DX_FN_GET_DIMS, da, 3);
    DxVal valid = dxilBinop(m, DX_TY_I1, DX_BIN_AND, dxilCmp(m, DX_ICMP_ULT, x, dxilExtract(m, DX_TY_I32, dims, 0)),
                            dxilCmp(m, DX_ICMP_ULT, y, dxilExtract(m, DX_TY_I32, dims, 1)), 0);
    if (e->is_pixel || !dxExecAlways(e, exec_v, v2_bb))
      valid = dxilBinop(m, DX_TY_I1, DX_BIN_AND, valid, dxGetVal(e, exec_v), 0);
    uint32_t op = dxilAddBlock(m), join = dxilAddBlock(m);
    dxilCondBr(m, valid, op, join);
    dxilSetBlock(m, op);
    DxVal aa[] = {dxilConstI32(m, DXOP_ATOMIC_BINOP), h, dxilConstI32(m, is_umin ? 6u : 7u), x, y, u32_undef, v64};
    (void)dxilCall(m, DX_FN_ATOMIC_BINOP_I64, aa, 7);   // result unused: MSC refuses the returning form
    dxilBr(m, join);
    dxilSetBlock(m, join);
    e->blk_exit[v2_bb] = join;
    return;
  }
  int plane = dim == 1u && (e->fn->wave64 || lane_min) && (is_or || is_umin || !strcmp(nm, "image_atomic_umax")) &&
              dmask == 1u && naddr == (a16 ? 1u : 2u);
  if ((plane || volume) && !is_dyn_view && !has_samp && v_bp < e->bp->nslots) {
    e->alloc_atom32 = 1;
    uint32_t idx = dxAllocResIdxEx(e, (uint16_t)v_bp, 0xffffu, 0u, DX_BIND_UAV, dim, 1);
    e->alloc_atom32 = 0;
    if (idx == UINT32_MAX) return;
    if (e->abi->res_heap[idx].comp_ty != 1u && e->abi->res_heap[idx].comp_ty != 3u) {
      dxFail(e, "atomic UAV class"); return;
    }
    // A store may have already registered the same UAV as polymorphic.
    // Request a uint handle and require a non-null atomic R32Uint view at bind.
    // R86-69: if this UAV is used exclusively by DXOP_GET_DIMS (is_null)-guarded 32-bit image atomics,
    // mark DX_ATOM_U32_ONLY so null slots bind textureViewID 0 cleanly without falling back.
    if (!(shaderGpucR69OffMask() & V2_R69_ATOM_U32_ONLY) && !e->uav_non_atom32[idx])
      e->abi->res_heap[idx].atomic_u32 = DX_ATOM_U32_ONLY;
    else
      e->abi->res_heap[idx].atomic_u32 = DX_ATOM_U32;
    DxVal h = dxGetStaticTypedHandle(e, idx, DX_BIND_UAV, dim, 1);
    if (e->failed) return;
    DxilMod *m = e->m;
    DxVal x = dxImgCo(e, addr_base, 0u, 0u, a16, 0), y = dxImgCo(e, addr_base, 0u, 1u, a16, 0);
    DxVal z = volume ? dxImgCo(e, addr_base, 0u, 2u, 0, 0) : u32_undef;
    DxVal data = dxGetVal(e, e->fn->args[addr_base + naddr]);
    // Use explicit level zero. An undef mip produced zero UAV dimensions on MSC.
    DxVal da[] = {dxilConstI32(m, DXOP_GET_DIMS), h, dxilConstI32(m, 0)};
    DxVal dims = dxilCall(m, DX_FN_GET_DIMS, da, 3);
    DxVal xin = dxilCmp(m, DX_ICMP_ULT, x, dxilExtract(m, DX_TY_I32, dims, 0));
    DxVal yin = dxilCmp(m, DX_ICMP_ULT, y, dxilExtract(m, DX_TY_I32, dims, 1));
    DxVal valid = dxilBinop(m, DX_TY_I1, DX_BIN_AND, xin, yin, 0);
    if (volume) {
      DxVal zin = dxilCmp(m, DX_ICMP_ULT, z, dxilExtract(m, DX_TY_I32, dims, 2));
      valid = dxilBinop(m, DX_TY_I1, DX_BIN_AND, valid, zin, 0);
    }
    if (e->is_pixel || !dxExecAlways(e, exec_v, v2_bb))
      valid = dxilBinop(m, DX_TY_I1, DX_BIN_AND, valid, dxGetVal(e, exec_v), 0);
    uint32_t entry = dxilCurBlock(m), op = dxilAddBlock(m), join = dxilAddBlock(m);
    dxilCondBr(m, valid, op, join);
    dxilSetBlock(m, op);
    uint32_t op_code = is_add ? 0u : is_or ? 2u : is_umin ? 6u : 7u;
    DxVal aa[] = {dxilConstI32(m, DXOP_ATOMIC_BINOP), h, dxilConstI32(m, op_code), x, y, z, data};
    DxVal prev = dxilCall(m, DX_FN_ATOMIC_BINOP_I32, aa, 7);
    dxilBr(m, join);
    dxilSetBlock(m, join);
    e->blk_exit[v2_bb] = join;
    if (in->type != V2_T_VOID) {
      DxVal result = dxilPhi(m, DX_TY_I32);
      dxilPhiAdd(m, result, prev, op);
      dxilPhiAdd(m, result, dxilConstI32(m, 0), entry);
      e->vmap[in->dst] = result;
    }
    return;
  }
  // Every other image atomic (non-plane/volume form, dynamic view, ...) has no DXIL lowering here. Refuse it
  // explicitly instead of letting it reach the SRV handle path below.
  if (!strncmp(nm, "image_atomic_", 13)) { dxFail(e, "IMG unsupported atomic %s dim=%u dmask=%x", nm, dim, dmask); return; }

  if (is_store) {
    DxVal cx = dxImgCo(e, addr_base, 0u, 0u, a16, 0);
    DxVal cy = (ncoord > 1u) ? dxImgCo(e, addr_base, 0u, 1u, a16, 0) : u32_undef;
    DxVal cz = (ncoord > 2u) ? dxImgCo(e, addr_base, 0u, 2u, a16, 0) : u32_undef;
    DxVal raw_dv[4];
    unsigned di = 0u;
    for (unsigned s = 0; s < 4u; s++) {
      if (((dmask >> s) & 1u) && addr_base + naddr + di < in->arg_off + in->nargs - 1u)
        raw_dv[s] = dxGetVal(e, e->fn->args[addr_base + naddr + di++]);
      else
        raw_dv[s] = dxilConstI32(e->m, 0u);
    }
    if (is_dyn_view) {
      DxVal row = dxGetVal(e, view_v);
      DxVal vcls = (e->v_view_cls[view_v] != DX_VAL_NONE) ? e->v_view_cls[view_v] : dxilConstI32(e->m, 0u);
      DxVal cond = dxilCmp(e->m, DX_ICMP_NE, row, dxilConstI32(e->m, 0u));
      if (!dxExecAlways(e, exec_v, v2_bb)) cond = dxilBinop(e->m, DX_TY_I1, DX_BIN_AND, dxGetVal(e, exec_v), cond, 0u);
      uint32_t st_bb = dxilAddBlock(e->m), cont_bb = dxilAddBlock(e->m);
      dxilCondBr(e->m, cond, st_bb, cont_bb);
      dxilSetBlock(e->m, st_bb);
      // Mark d->uavDirty bit for this dynamic row
      {
        uint32_t mk_bb = dxilAddBlock(e->m), mk_end = dxilAddBlock(e->m);
        dxilCondBr(e->m, dxilCmp(e->m, DX_ICMP_ULT, row, dxilConstI32(e->m, 262144u)), mk_bb, mk_end);
        dxilSetBlock(e->m, mk_bb);
        DxVal boff = dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, row, dxilConstI32(e->m, 5u), 0u), dxilConstI32(e->m, 2u), 0u);
        DxVal bit  = dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, dxilConstI32(e->m, 1u), dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, row, dxilConstI32(e->m, 31u), 0u), 0u);
        DxVal aa[7] = { dxilConstI32(e->m, DXOP_ATOMIC_BINOP), dxGetUavDirtyH(e), dxilConstI32(e->m, 2u), boff, u32_undef, u32_undef, bit };
        (void)dxilCall(e->m, DX_FN_ATOMIC_BINOP_I32, aa, 7u);
        dxilBr(e->m, mk_end);
        dxilSetBlock(e->m, mk_end);
      }
      uint32_t f_bb = dxilAddBlock(e->m), ni_bb = dxilAddBlock(e->m), u_bb = dxilAddBlock(e->m), i_bb = dxilAddBlock(e->m);
      dxilCondBr(e->m, dxilCmp(e->m, DX_ICMP_EQ, vcls, dxilConstI32(e->m, 0u)), f_bb, ni_bb);
      dxilSetBlock(e->m, f_bb);
      {
        DxVal hf = dxGetDynViewHandle(e, row, DX_BIND_UAV, (uint8_t)dim, 0u, dyn_non_unif);
        DxVal sa[10] = { dxilConstI32(e->m, DXOP_TEX_STORE), hf, cx, cy, cz,
                         dxAsF32(e, raw_dv[0]), dxAsF32(e, raw_dv[1]), dxAsF32(e, raw_dv[2]), dxAsF32(e, raw_dv[3]),
                         dxilConstI8(e->m, (uint8_t)(dmask ? dmask : 15u)) };
        dxilCall(e->m, DX_FN_TEX_STORE_F32, sa, 10u);
        dxilBr(e->m, cont_bb);
      }
      dxilSetBlock(e->m, ni_bb);
      dxilCondBr(e->m, dxilCmp(e->m, DX_ICMP_EQ, vcls, dxilConstI32(e->m, 1u)), u_bb, i_bb);
      dxilSetBlock(e->m, u_bb);
      {
        DxVal hu = dxGetDynViewHandle(e, row, DX_BIND_UAV, (uint8_t)dim, 1u, dyn_non_unif);
        DxVal sa[10] = { dxilConstI32(e->m, DXOP_TEX_STORE), hu, cx, cy, cz,
                         raw_dv[0], raw_dv[1], raw_dv[2], raw_dv[3], dxilConstI8(e->m, (uint8_t)(dmask ? dmask : 15u)) };
        dxilCall(e->m, DX_FN_TEX_STORE_I32, sa, 10u);
        dxilBr(e->m, cont_bb);
      }
      dxilSetBlock(e->m, i_bb);
      {
        DxVal hi = dxGetDynViewHandle(e, row, DX_BIND_UAV, (uint8_t)dim, 2u, dyn_non_unif);
        DxVal sa[10] = { dxilConstI32(e->m, DXOP_TEX_STORE), hi, cx, cy, cz,
                         raw_dv[0], raw_dv[1], raw_dv[2], raw_dv[3], dxilConstI8(e->m, (uint8_t)(dmask ? dmask : 15u)) };
        dxilCall(e->m, DX_FN_TEX_STORE_I32, sa, 10u);
        dxilBr(e->m, cont_bb);
      }
      dxilSetBlock(e->m, cont_bb);
      e->blk_exit[v2_bb] = cont_bb;
      return;
    }
    if (!is_dyn_view && (v_bp != 0xfffffffeu || e->v_phi_inst[view_v] < e->fn->ninst)) {
      int is_phi = (v_bp == 0xfffffffeu);
      uint32_t ridx = 0u;
      DxVal phi_idx = DX_VAL_NONE, vcls = DX_VAL_NONE;
      int use_any = 0;
      if (is_phi) {
        phi_idx = dxGetSlotPhi(e, e->v_phi_inst[view_v], DX_BIND_UAV, (uint8_t)dim, 3u, &vcls);
        if (e->failed) return;
        use_any = 1;
      } else {
        uint16_t uw = (v_bp == 0xfffeu) ? e->v_raw_uw[view_v] : 0xffffu;
        uint32_t off = (v_bp == 0xfffeu) ? e->v_raw_off[view_v] : 0u;
        ridx = dxAllocResIdxEx(e, (uint16_t)v_bp, uw, off, DX_BIND_UAV, (uint8_t)dim, 3u);
        if (ridx == UINT32_MAX) return;
        if (e->abi->res_heap[ridx].comp_ty == 3u) {
          vcls = dxGetUserWord(e, 256u + ridx);
          use_any = 1;
        }
      }
      if (use_any) {
      int exec_always = dxExecAlways(e, exec_v, v2_bb);
      uint32_t cont_bb = dxilAddBlock(e->m);
      if (!exec_always) {
        uint32_t st_bb = dxilAddBlock(e->m);
        dxilCondBr(e->m, dxGetVal(e, exec_v), st_bb, cont_bb);
        dxilSetBlock(e->m, st_bb);
      }
      uint32_t f_bb = dxilAddBlock(e->m), ni_bb = dxilAddBlock(e->m), u_bb = dxilAddBlock(e->m), i_bb = dxilAddBlock(e->m);
      dxilCondBr(e->m, dxilCmp(e->m, DX_ICMP_EQ, vcls, dxilConstI32(e->m, 0u)), f_bb, ni_bb);
      dxilSetBlock(e->m, f_bb);
      {
        DxVal hf = is_phi ? dxGetStaticDynIdxTypedHandle(e, phi_idx, DX_BIND_UAV, (uint8_t)dim, 0u)
                          : dxGetStaticTypedHandle(e, ridx, DX_BIND_UAV, (uint8_t)dim, 0u);
        DxVal sa[10] = { dxilConstI32(e->m, DXOP_TEX_STORE), hf, cx, cy, cz,
                         dxAsF32(e, raw_dv[0]), dxAsF32(e, raw_dv[1]), dxAsF32(e, raw_dv[2]), dxAsF32(e, raw_dv[3]),
                         dxilConstI8(e->m, (uint8_t)(dmask ? dmask : 15u)) };
        dxilCall(e->m, DX_FN_TEX_STORE_F32, sa, 10u);
        dxilBr(e->m, cont_bb);
      }
      dxilSetBlock(e->m, ni_bb);
      dxilCondBr(e->m, dxilCmp(e->m, DX_ICMP_EQ, vcls, dxilConstI32(e->m, 1u)), u_bb, i_bb);
      dxilSetBlock(e->m, u_bb);
      {
        DxVal hu = is_phi ? dxGetStaticDynIdxTypedHandle(e, phi_idx, DX_BIND_UAV, (uint8_t)dim, 1u)
                          : dxGetStaticTypedHandle(e, ridx, DX_BIND_UAV, (uint8_t)dim, 1u);
        DxVal sa[10] = { dxilConstI32(e->m, DXOP_TEX_STORE), hu, cx, cy, cz,
                         raw_dv[0], raw_dv[1], raw_dv[2], raw_dv[3], dxilConstI8(e->m, (uint8_t)(dmask ? dmask : 15u)) };
        dxilCall(e->m, DX_FN_TEX_STORE_I32, sa, 10u);
        dxilBr(e->m, cont_bb);
      }
      dxilSetBlock(e->m, i_bb);
      {
        DxVal hi = is_phi ? dxGetStaticDynIdxTypedHandle(e, phi_idx, DX_BIND_UAV, (uint8_t)dim, 2u)
                          : dxGetStaticTypedHandle(e, ridx, DX_BIND_UAV, (uint8_t)dim, 2u);
        DxVal sa[10] = { dxilConstI32(e->m, DXOP_TEX_STORE), hi, cx, cy, cz,
                         raw_dv[0], raw_dv[1], raw_dv[2], raw_dv[3], dxilConstI8(e->m, (uint8_t)(dmask ? dmask : 15u)) };
        dxilCall(e->m, DX_FN_TEX_STORE_I32, sa, 10u);
        dxilBr(e->m, cont_bb);
      }
      dxilSetBlock(e->m, cont_bb);
      e->blk_exit[v2_bb] = cont_bb;
      return;
      }
    }
    view_cls = dxResolveViewCls(e, view_v, DX_BIND_UAV, (uint8_t)dim, view_cls);
    DxVal h = dxGetViewHandle(e, view_v, DX_BIND_UAV, (uint8_t)dim, view_cls);
    if (e->failed) return;
    DxVal dv[4];
    for (unsigned s = 0; s < 4u; s++) dv[s] = (view_cls == 0u) ? dxAsF32(e, raw_dv[s]) : raw_dv[s];
    int exec_always = dxExecAlways(e, exec_v, v2_bb);
    uint32_t cont_bb = 0u;
    if (!exec_always) {
      uint32_t st_bb = dxilAddBlock(e->m);
      cont_bb = dxilAddBlock(e->m);
      dxilCondBr(e->m, dxGetVal(e, exec_v), st_bb, cont_bb);
      dxilSetBlock(e->m, st_bb);
    }
    DxVal sa[10] = {
      dxilConstI32(e->m, DXOP_TEX_STORE), h, cx, cy, cz,
      dv[0], dv[1], dv[2], dv[3], dxilConstI8(e->m, (uint8_t)(dmask ? dmask : 15u))
    };
    dxilCall(e->m, (view_cls == 0u) ? DX_FN_TEX_STORE_F32 : DX_FN_TEX_STORE_I32, sa, 10u);
    if (!exec_always) {
      dxilBr(e->m, cont_bb);
      dxilSetBlock(e->m, cont_bb);
      e->blk_exit[v2_bb] = cont_bb;
    }
    return;
  }

  if (is_load && is_dyn_view) {
    int has_mip = !strcmp(nm, "image_load_mip");
    DxVal cx = dxImgCo(e, addr_base, 0u, 0u, a16, 0);
    DxVal cy = (ncoord > 1u) ? dxImgCo(e, addr_base, 0u, 1u, a16, 0) : u32_undef;
    DxVal cz = (ncoord > 2u) ? dxImgCo(e, addr_base, 0u, 2u, a16, 0) : u32_undef;
    DxVal mip = has_mip ? dxImgCo(e, addr_base, 0u, ncoord, a16, 0) : dxilConstI32(e->m, 0u);
    DxVal row = dxGetVal(e, view_v);
    DxVal vcls = (e->v_view_cls[view_v] != DX_VAL_NONE) ? e->v_view_cls[view_v] : dxilConstI32(e->m, 0u);
    uint32_t pre_bb = dxilCurBlock(e->m);
    uint32_t ld_bb = dxilAddBlock(e->m), f_bb = dxilAddBlock(e->m), ni_bb = dxilAddBlock(e->m), u_bb = dxilAddBlock(e->m), i_bb = dxilAddBlock(e->m), cont_bb = dxilAddBlock(e->m);
    DxVal lcond = dxilCmp(e->m, DX_ICMP_NE, row, dxilConstI32(e->m, 0u));
    if (!dxExecAlways(e, exec_v, v2_bb)) lcond = dxilBinop(e->m, DX_TY_I1, DX_BIN_AND, dxGetVal(e, exec_v), lcond, 0u);
    dxilCondBr(e->m, lcond, ld_bb, cont_bb);
    dxilSetBlock(e->m, ld_bb);
    dxilCondBr(e->m, dxilCmp(e->m, DX_ICMP_EQ, vcls, dxilConstI32(e->m, 0u)), f_bb, ni_bb);
    DxVal vf[4], vu[4], vi[4];
    dxilSetBlock(e->m, f_bb);
    {
      DxVal hf = dxGetDynViewHandle(e, row, DX_BIND_SRV, (uint8_t)dim, 0u, dyn_non_unif);
      DxVal la[9] = { dxilConstI32(e->m, DXOP_TEX_LOAD), hf, mip, cx, cy, cz, u32_undef, u32_undef, u32_undef };
      DxVal rf = dxilCall(e->m, DX_FN_TEX_LOAD_F32, la, 9u);
      for (unsigned ch = 0; ch < 4u; ch++) vf[ch] = ((dmask >> ch) & 1u) ? dxFromF32(e, dxilExtract(e->m, DX_TY_FLOAT, rf, ch)) : dxilConstI32(e->m, 0u);
      dxilBr(e->m, cont_bb);
    }
    dxilSetBlock(e->m, ni_bb);
    dxilCondBr(e->m, dxilCmp(e->m, DX_ICMP_EQ, vcls, dxilConstI32(e->m, 1u)), u_bb, i_bb);
    dxilSetBlock(e->m, u_bb);
    {
      DxVal hu = dxGetDynViewHandle(e, row, DX_BIND_SRV, (uint8_t)dim, 1u, dyn_non_unif);
      DxVal la[9] = { dxilConstI32(e->m, DXOP_TEX_LOAD), hu, mip, cx, cy, cz, u32_undef, u32_undef, u32_undef };
      DxVal ru = dxilCall(e->m, DX_FN_TEX_LOAD_I32, la, 9u);
      for (unsigned ch = 0; ch < 4u; ch++) vu[ch] = ((dmask >> ch) & 1u) ? dxilExtract(e->m, DX_TY_I32, ru, ch) : dxilConstI32(e->m, 0u);
      dxilBr(e->m, cont_bb);
    }
    dxilSetBlock(e->m, i_bb);
    {
      DxVal hi = dxGetDynViewHandle(e, row, DX_BIND_SRV, (uint8_t)dim, 2u, dyn_non_unif);
      DxVal la[9] = { dxilConstI32(e->m, DXOP_TEX_LOAD), hi, mip, cx, cy, cz, u32_undef, u32_undef, u32_undef };
      DxVal ri = dxilCall(e->m, DX_FN_TEX_LOAD_I32, la, 9u);
      for (unsigned ch = 0; ch < 4u; ch++) vi[ch] = ((dmask >> ch) & 1u) ? dxilExtract(e->m, DX_TY_I32, ri, ch) : dxilConstI32(e->m, 0u);
      dxilBr(e->m, cont_bb);
    }
    dxilSetBlock(e->m, cont_bb);
    e->blk_exit[v2_bb] = cont_bb;
    DxVal parts[4];
    uint8_t np = 0u;
    DxVal c0 = dxilConstI32(e->m, 0u);
    for (unsigned ch = 0; ch < 4u; ch++) {
      if ((dmask >> ch) & 1u) {
        DxVal phi = dxilPhi(e->m, DX_TY_I32);
        dxilPhiAdd(e->m, phi, c0, pre_bb);
        dxilPhiAdd(e->m, phi, vf[ch], f_bb);
        dxilPhiAdd(e->m, phi, vu[ch], u_bb);
        dxilPhiAdd(e->m, phi, vi[ch], i_bb);
        parts[np++] = phi;
      }
    }
    if (d16) np = dxPackImage16(e, in, parts, np, vcls);
    if (np) dxSetMultiRes(e, in->dst, parts, np);
    return;
  }

  if (is_load && !is_dyn_view && (v_bp != 0xfffffffeu || e->v_phi_inst[view_v] < e->fn->ninst)) {
    int is_phi = (v_bp == 0xfffffffeu);
    uint32_t ridx = 0u;
    DxVal phi_idx = DX_VAL_NONE, vcls = DX_VAL_NONE;
    int use_any = 0;
    if (is_phi) {
      phi_idx = dxGetSlotPhi(e, e->v_phi_inst[view_v], DX_BIND_SRV, (uint8_t)dim, 3u, &vcls);
      if (e->failed) return;
      use_any = 1;
    } else {
      uint16_t uw = (v_bp == 0xfffeu) ? e->v_raw_uw[view_v] : 0xffffu;
      uint32_t off = (v_bp == 0xfffeu) ? e->v_raw_off[view_v] : 0u;
      ridx = dxAllocResIdxEx(e, (uint16_t)v_bp, uw, off, DX_BIND_SRV, (uint8_t)dim, 3u);
      if (ridx == UINT32_MAX) return;
      if (e->abi->res_heap[ridx].comp_ty == 3u) {
        vcls = dxGetUserWord(e, 256u + ridx);
        use_any = 1;
      }
    }
    if (use_any) {
      int has_mip = !strcmp(nm, "image_load_mip");
      DxVal cx = dxImgCo(e, addr_base, 0u, 0u, a16, 0);
      DxVal cy = (ncoord > 1u) ? dxImgCo(e, addr_base, 0u, 1u, a16, 0) : u32_undef;
      DxVal cz = (ncoord > 2u) ? dxImgCo(e, addr_base, 0u, 2u, a16, 0) : u32_undef;
      DxVal mip = has_mip ? dxImgCo(e, addr_base, 0u, ncoord, a16, 0) : dxilConstI32(e->m, 0u);
      uint32_t f_bb = dxilAddBlock(e->m), ni_bb = dxilAddBlock(e->m), u_bb = dxilAddBlock(e->m), i_bb = dxilAddBlock(e->m), cont_bb = dxilAddBlock(e->m);
      dxilCondBr(e->m, dxilCmp(e->m, DX_ICMP_EQ, vcls, dxilConstI32(e->m, 0u)), f_bb, ni_bb);
      DxVal vf[4], vu[4], vi[4];
      dxilSetBlock(e->m, f_bb);
      {
        DxVal hf = is_phi ? dxGetStaticDynIdxTypedHandle(e, phi_idx, DX_BIND_SRV, (uint8_t)dim, 0u)
                          : dxGetStaticTypedHandle(e, ridx, DX_BIND_SRV, (uint8_t)dim, 0u);
        DxVal la[9] = { dxilConstI32(e->m, DXOP_TEX_LOAD), hf, mip, cx, cy, cz, u32_undef, u32_undef, u32_undef };
        DxVal rf = dxilCall(e->m, DX_FN_TEX_LOAD_F32, la, 9u);
        for (unsigned ch = 0; ch < 4u; ch++) vf[ch] = ((dmask >> ch) & 1u) ? dxFromF32(e, dxilExtract(e->m, DX_TY_FLOAT, rf, ch)) : dxilConstI32(e->m, 0u);
        dxilBr(e->m, cont_bb);
      }
      dxilSetBlock(e->m, ni_bb);
      dxilCondBr(e->m, dxilCmp(e->m, DX_ICMP_EQ, vcls, dxilConstI32(e->m, 1u)), u_bb, i_bb);
      dxilSetBlock(e->m, u_bb);
      {
        DxVal hu = is_phi ? dxGetStaticDynIdxTypedHandle(e, phi_idx, DX_BIND_SRV, (uint8_t)dim, 1u)
                          : dxGetStaticTypedHandle(e, ridx, DX_BIND_SRV, (uint8_t)dim, 1u);
        DxVal la[9] = { dxilConstI32(e->m, DXOP_TEX_LOAD), hu, mip, cx, cy, cz, u32_undef, u32_undef, u32_undef };
        DxVal ru = dxilCall(e->m, DX_FN_TEX_LOAD_I32, la, 9u);
        for (unsigned ch = 0; ch < 4u; ch++) vu[ch] = ((dmask >> ch) & 1u) ? dxilExtract(e->m, DX_TY_I32, ru, ch) : dxilConstI32(e->m, 0u);
        dxilBr(e->m, cont_bb);
      }
      dxilSetBlock(e->m, i_bb);
      {
        DxVal hi = is_phi ? dxGetStaticDynIdxTypedHandle(e, phi_idx, DX_BIND_SRV, (uint8_t)dim, 2u)
                          : dxGetStaticTypedHandle(e, ridx, DX_BIND_SRV, (uint8_t)dim, 2u);
        DxVal la[9] = { dxilConstI32(e->m, DXOP_TEX_LOAD), hi, mip, cx, cy, cz, u32_undef, u32_undef, u32_undef };
        DxVal ri = dxilCall(e->m, DX_FN_TEX_LOAD_I32, la, 9u);
        for (unsigned ch = 0; ch < 4u; ch++) vi[ch] = ((dmask >> ch) & 1u) ? dxilExtract(e->m, DX_TY_I32, ri, ch) : dxilConstI32(e->m, 0u);
        dxilBr(e->m, cont_bb);
      }
      dxilSetBlock(e->m, cont_bb);
      e->blk_exit[v2_bb] = cont_bb;
      DxVal parts[4];
      uint8_t np = 0u;
      for (unsigned ch = 0; ch < 4u; ch++) {
        if ((dmask >> ch) & 1u) {
          DxVal phi = dxilPhi(e->m, DX_TY_I32);
          dxilPhiAdd(e->m, phi, vf[ch], f_bb);
          dxilPhiAdd(e->m, phi, vu[ch], u_bb);
          dxilPhiAdd(e->m, phi, vi[ch], i_bb);
          parts[np++] = phi;
        }
      }
      if (d16) np = dxPackImage16(e, in, parts, np, vcls);
      if (np) dxSetMultiRes(e, in->dst, parts, np);
      return;
    }
  }

  // A view of a kind known now (a fact): the read below, packed to halves as the open form does. A row found at run time has returned above.
  if (d16 && is_load && !(e->vp && e->vp->specialize == VARIANT_MSC_SLOT_CLASSES)) { dxFail(e, "unhandled D16 load class"); return; }

  if (is_resinfo && !is_dyn_view && v_bp != 0xfffffffeu) {
    uint16_t uw = (v_bp == 0xfffeu) ? e->v_raw_uw[view_v] : 0xffffu;
    uint32_t off = (v_bp == 0xfffeu) ? e->v_raw_off[view_v] : 0u;
    uint32_t ridx = dxAllocResIdxEx(e, (uint16_t)v_bp, uw, off, DX_BIND_SRV, (uint8_t)dim, 3u);
    if (ridx == UINT32_MAX) return;
    DxVal rh = dxGetStaticTypedHandle(e, ridx, DX_BIND_SRV, (uint8_t)dim, 0u);
    DxVal mip = dxGetVal(e, e->fn->args[addr_base]);
    DxVal da[3] = { dxilConstI32(e->m, DXOP_GET_DIMS), rh, mip };
    DxVal dm = dxilCall(e->m, DX_FN_GET_DIMS, da, 3u);
    DxVal parts[4];
    uint8_t np = 0u;
    for (unsigned ch = 0; ch < 4u; ch++) {
      if ((dmask >> ch) & 1u) {
        DxVal dv = dxilExtract(e->m, DX_TY_I32, dm, ch);
        if (dim == 3u && ch == 2u) dv = dxilBinop(e->m, DX_TY_I32, DX_BIN_MUL, dv, dxilConstI32(e->m, 6u), 0u);
        parts[np++] = dv;
      }
    }
    if (np) dxSetMultiRes(e, in->dst, parts, np);
    return;
  }

  view_cls = dxResolveViewCls(e, view_v, DX_BIND_SRV, (uint8_t)dim,
                              (!is_dyn_view && v_bp != 0xfffffffeu && (is_lod || (e->is_pixel && is_sample))) ? 3u : view_cls);
  if (is_sample || is_resinfo || is_lod) view_cls = 0u;
  int defer_static_gather = is_gather && !is_dyn_view && v_bp != 0xfffffffeu && (strstr(nm, "_c") == NULL);
  uint8_t handle_cls = (!is_dyn_view && v_bp != 0xfffffffeu && (is_lod || (e->is_pixel && is_sample))) ? 3u : view_cls;
  DxVal h = (!is_dyn_view && !defer_static_gather) ? dxGetViewHandle(e, view_v, DX_BIND_SRV, (uint8_t)dim, handle_cls) :
            (is_dyn_view && is_resinfo) ? dxGetViewHandle(e, view_v, DX_BIND_SRV, (uint8_t)dim, view_cls) : DX_VAL_NONE;
  if (e->failed) return;
  DxVal res = DX_VAL_NONE;

  if (is_load) {
    int has_mip = !strcmp(nm, "image_load_mip");
    DxVal cx = dxImgCo(e, addr_base, 0u, 0u, a16, 0);
    DxVal cy = (ncoord > 1u) ? dxImgCo(e, addr_base, 0u, 1u, a16, 0) : u32_undef;
    DxVal cz = (ncoord > 2u) ? dxImgCo(e, addr_base, 0u, 2u, a16, 0) : u32_undef;
    DxVal mip = has_mip ? dxImgCo(e, addr_base, 0u, ncoord, a16, 0) : dxilConstI32(e->m, 0u);
    DxVal la[9] = {
      dxilConstI32(e->m, DXOP_TEX_LOAD), h, mip, cx, cy, cz,
      u32_undef, u32_undef, u32_undef
    };
    res = dxilCall(e->m, (view_cls == 0u) ? DX_FN_TEX_LOAD_F32 : DX_FN_TEX_LOAD_I32, la, 9u);
  } else if (is_resinfo) {
    DxVal mip = dxGetVal(e, e->fn->args[addr_base]);
    DxVal da[3] = { dxilConstI32(e->m, DXOP_GET_DIMS), h, mip };
    DxVal dm = dxilCall(e->m, DX_FN_GET_DIMS, da, 3u);
    DxVal valid = is_dyn_view ? dxilCmp(e->m, DX_ICMP_NE, dxGetVal(e, view_v), dxilConstI32(e->m, 0u)) : DX_VAL_NONE;
    DxVal parts[4];
    uint8_t np = 0u;
    for (unsigned ch = 0; ch < 4u; ch++) {
      if ((dmask >> ch) & 1u) {
        DxVal dv = dxilExtract(e->m, DX_TY_I32, dm, ch);
        if (dim == 3u && ch == 2u) dv = dxilBinop(e->m, DX_TY_I32, DX_BIN_MUL, dv, dxilConstI32(e->m, 6u), 0u);
        if (is_dyn_view) dv = dxilSelect(e->m, DX_TY_I32, valid, dv, dxilConstI32(e->m, 0u));
        parts[np++] = dv;
      }
    }
    if (np) dxSetMultiRes(e, in->dst, parts, np);
    return;
  } else if (is_lod) {
    if (!has_samp || samp_v >= e->fn->nval || e->v_bp_slot[samp_v] == UINT32_MAX) {
      dxFail(e, "IMG lod unresolved sampler"); return;
    }
    int is_dyn_samp = (e->v_bp_slot[samp_v] == DX_SLOT_DYN);
    DxVal sh = DX_VAL_NONE;
    if (!is_dyn_samp) {
      if (e->v_is_csamp[samp_v]) {
        const V2Inst *si = &e->fn->insts[e->fn->def_inst[samp_v]];
        uint32_t sw[4] = {0,0,0,0};
        for (uint32_t k = 0; k < 4u && k < si->nargs; k++) dxTryConstU32(e, e->fn->args[si->arg_off + k], &sw[k]);
        sh = dxGetSampHandle(e, DX_SBIND_CONST, 0xffffu, sw, 0u);
      } else {
        sh = dxGetSampHandle(e, DX_SBIND_SLOT, (uint16_t)e->v_bp_slot[samp_v], NULL, 0u);
      }
    }
    DxVal c0 = dxImgCo(e, addr_base, 0u, 0u, a16, 1);
    DxVal c1 = (ncoord > 1u) ? dxImgCo(e, addr_base, 0u, 1u, a16, 1) : f32_undef;
    DxVal c2 = (ncoord > 2u && dim == 2u) ? dxImgCo(e, addr_base, 0u, 2u, a16, 1) : f32_undef;
    int need_dyn_guard = is_dyn_view || is_dyn_samp;
    uint32_t pre_bb = dxilCurBlock(e->m), ok_bb = pre_bb, out_bb = pre_bb;
    if (need_dyn_guard) {
      DxVal z0 = dxilConstI32(e->m, 0u);
      DxVal gc = is_dyn_view ? dxilCmp(e->m, DX_ICMP_NE, dxGetVal(e, view_v), z0) : dxilConstI1(e->m, true);
      if (is_dyn_samp) {
        DxVal sc = dxilCmp(e->m, DX_ICMP_NE, dxGetVal(e, samp_v), z0);
        gc = is_dyn_view ? dxilBinop(e->m, DX_TY_I1, DX_BIN_AND, gc, sc, 0u) : sc;
      }
      ok_bb = dxilAddBlock(e->m); out_bb = dxilAddBlock(e->m);
      dxilCondBr(e->m, gc, ok_bb, out_bb);
      dxilSetBlock(e->m, ok_bb);
      if (is_dyn_samp) {
        int snu = (e->fn->def_inst[samp_v] < e->fn->ninst && e->fn->insts[e->fn->def_inst[samp_v]].uni < V2_UNI_SIMD32);
        sh = dxGetDynSampHandle(e, dxGetVal(e, samp_v), 0, snu);
      }
      if (is_dyn_view) h = dxGetDynViewHandle(e, dxGetVal(e, view_v), DX_BIND_SRV, (uint8_t)dim, 0u, dyn_non_unif);
    }
    DxVal lparts[4]; uint8_t nlp = 0u;
    DxVal z32 = dxilConstI32(e->m, 0u);
    if (dmask & 1u) {
      DxVal la[7] = { dxilConstI32(e->m, DXOP_CALC_LOD), h, sh, c0, c1, c2, dxilConstI1(e->m, true) };
      lparts[nlp++] = dxFromF32(e, dxilCall(e->m, DX_FN_CALC_LOD, la, 7u));
    }
    if (dmask & 2u) {
      DxVal la[7] = { dxilConstI32(e->m, DXOP_CALC_LOD), h, sh, c0, c1, c2, dxilConstI1(e->m, false) };
      lparts[nlp++] = dxFromF32(e, dxilCall(e->m, DX_FN_CALC_LOD, la, 7u));
    }
    if (dmask & 4u) lparts[nlp++] = z32;
    if (dmask & 8u) lparts[nlp++] = z32;
    if (need_dyn_guard) {
      dxilBr(e->m, out_bb);
      dxilSetBlock(e->m, out_bb);
      e->blk_exit[v2_bb] = out_bb;
      for (uint8_t k = 0; k < nlp; k++) {
        DxVal phi = dxilPhi(e->m, DX_TY_I32);
        dxilPhiAdd(e->m, phi, z32, pre_bb);
        dxilPhiAdd(e->m, phi, lparts[k], ok_bb);
        lparts[k] = phi;
      }
    }
    if (nlp) dxSetMultiRes(e, in->dst, lparts, nlp);
    return;
  } else if (is_sample || is_gather) {
    if (!has_samp || samp_v >= e->fn->nval || e->v_bp_slot[samp_v] == UINT32_MAX) {
      dxFail(e, "IMG unresolved sampler %s", nm); return;
    }
    int is_cmp = (strstr(nm, "_c_") != NULL || (strlen(nm) >= 2 && !strcmp(nm + strlen(nm) - 2, "_c")));
    int is_dyn_samp = (e->v_bp_slot[samp_v] == DX_SLOT_DYN);
    int zero_stays = 0;   // a missing picture reads as 0 without a test of the result
    DxVal sh = DX_VAL_NONE;
    if (!is_dyn_samp) {
      if (e->v_is_csamp[samp_v]) {
        const V2Inst *si = &e->fn->insts[e->fn->def_inst[samp_v]];
        uint32_t sw[4] = {0,0,0,0};
        for (uint32_t k = 0; k < 4u && k < si->nargs; k++) dxTryConstU32(e, e->fn->args[si->arg_off + k], &sw[k]);
        sh = dxGetSampHandle(e, DX_SBIND_CONST, 0xffffu, sw, (uint8_t)is_cmp);
        zero_stays = e->is_pixel && (e->fn->c->p->flags & GPU_F_PROVEN) && dxStandInZero(sw);
      } else {
        sh = dxGetSampHandle(e, DX_SBIND_SLOT, (uint16_t)e->v_bp_slot[samp_v], NULL, (uint8_t)is_cmp);
      }
    }
    int mo = 0, mb = 0, md = 0, ml = 0, mlz = 0, mcl = 0;
    const char *p = nm + (is_gather || four ? 13 : 12);
    while (*p) {
      if (!strncmp(p, "_lz", 3)) { mlz = 1; p += 3; }
      else if (!strncmp(p, "_cl", 3)) { mcl = 1; p += 3; }
      else if (!strncmp(p, "_c", 2)) { p += 2; }
      else if (!strncmp(p, "_b", 2)) { mb = 1; p += 2; }
      else if (!strncmp(p, "_d", 2)) { md = 1; p += 2; }
      else if (!strncmp(p, "_l", 2)) { ml = 1; p += 2; }
      else if (!strncmp(p, "_o", 2)) { mo = 1; p += 2; }
      else break;
    }
    if ((mb || mcl) && !e->is_pixel) { dxFail(e, "IMG bias/clamp %s", nm); return; }
    if (mb && (md || ml || mlz || is_cmp)) { dxFail(e, "IMG combo bias %s", nm); return; }
    unsigned at = 0u;
    DxVal off0 = u32_undef, off1 = u32_undef, off2 = u32_undef;
    if (mo) {
      uint32_t oc = 0u;
      V2Val offset = e->fn->args[addr_base + at];
      if (dxTryConstU32(e, offset, &oc)) {
        int32_t ox = ((int32_t)(oc << 26)) >> 26;
        int32_t oy = ((int32_t)(oc << 18)) >> 26;
        int32_t oz = ((int32_t)(oc << 10)) >> 26;
        off0 = dxilConstI32(e->m, (uint32_t)ox);
        if (ncoord > 1u) off1 = dxilConstI32(e->m, (uint32_t)oy);
        if (dim == 2u)   off2 = dxilConstI32(e->m, (uint32_t)oz);
      } else if (four || (e->fn->wave64 && is_gather && !e->is_pixel && dim == 1 && !is_cmp)) {
        // GFX10 uses signed six-bit offsets in consecutive bytes.
        DxVal packed = dxGetVal(e, offset);
        DxVal x = dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, packed, dxilConstI32(e->m, 26), 0);
        DxVal y = dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, packed, dxilConstI32(e->m, 18), 0);
        off0 = dxilBinop(e->m, DX_TY_I32, DX_BIN_ASHR, x, dxilConstI32(e->m, 26), 0);
        off1 = dxilBinop(e->m, DX_TY_I32, DX_BIN_ASHR, y, dxilConstI32(e->m, 26), 0);
      } else { dxFail(e, "IMG non-const offset %s", nm); return; }
      at++;
    }
    DxVal bias_val = f32_undef;
    if (mb) bias_val = dxImgCo(e, addr_base, at++, 0u, a16, 1);
    // Dynamic raw S# rows encode signed 6.8 LOD bias in word 2.
    // Interned descriptors have zero there. Static samplers already
    // carry bias in the bound Metal sampler.
    int biased = mb;
    if (is_dyn_samp && !is_cmp && !is_gather && !ml && !mlz) {
      const V2Inst *si = &e->fn->insts[e->fn->def_inst[samp_v]];
      if (si->kind == V2_OP_RESOLVE_SAMP && si->nargs >= 4) {
        V2Val v = e->fn->args[si->arg_off + 2];
        uint32_t w;
        if (!dxTryConstU32(e, v, &w) || (w & 0x3fffu)) {
          DxVal sh18 = dxilConstI32(e->m, 18);
          DxVal bits = dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, dxGetVal(e, v), sh18, 0);
          bits = dxilBinop(e->m, DX_TY_I32, DX_BIN_ASHR, bits, sh18, 0);
          DxVal raw = dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_MUL, dxilCast(e->m, DX_TY_FLOAT, DX_CAST_SITOFP, bits),
                                dxilConstF32(e->m, 1.0f / 256.0f), e->fp_fmf);
          bias_val = mb ? dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_ADD, bias_val, raw, e->fp_fmf) : raw;
          biased = 1;
        }
      }
    }
    DxVal cmp_val = f32_undef;
    if (is_cmp) cmp_val = dxAsF32(e, dxGetVal(e, e->fn->args[addr_base + at++]));
    unsigned d_idx = at;
    if (md) at += (dim == 0u || dim == 4u) ? 2u : (dim == 2u) ? 6u : 4u;
    DxVal c0 = dxImgCo(e, addr_base, at, 0u, a16, 1);
    DxVal c1 = (ncoord > 1u) ? dxImgCo(e, addr_base, at, 1u, a16, 1) : f32_undef;
    DxVal c2 = (ncoord > 2u) ? dxImgCo(e, addr_base, at, 2u, a16, 1) : f32_undef;
    DxVal c3 = f32_undef;
    DxVal clamp_val = mcl ? dxImgCo(e, addr_base, at, ncoord, a16, 1) : f32_undef;
    DxVal cube_face = DX_VAL_NONE;
    if (dim == 4u || dim == 5u) {
      DxVal *z = dim == 4u ? &c1 : &c2;
      DxVal zero = dxilConstF32(e->m, 0.0f);
      DxVal pos = dxilSelect(e->m, DX_TY_FLOAT, dxilCmp(e->m, DX_FCMP_OGT, *z, zero), *z, zero);
      *z = dxCallUnaryF32(e, DXOP_ROUND_NE, dxCallBinF32(e, DXOP_FMIN, pos, dxilConstF32(e->m, 65535.0f)));
    }
    if (dim == 3u) {
      // Exact AMD CubeArray decode (images.metal:157-163)
      DxVal cl = dxCallBinF32(e, DXOP_FMIN, dxCallBinF32(e, DXOP_FMAX, c2, dxilConstF32(e->m, 0.0f)), dxilConstF32(e->m, 65535.0f));
      DxVal k  = dxilCast(e->m, DX_TY_I32, DX_CAST_FPTOUI, dxCallUnaryF32(e, DXOP_ROUND_NE, cl));
      cube_face = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, k, dxilConstI32(e->m, 7u), 0u);
      c3 = dxilCast(e->m, DX_TY_FLOAT, DX_CAST_UITOFP, dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, k, dxilConstI32(e->m, 3u), 0u));
      DxVal f15 = dxilConstF32(e->m, 1.5f), f2 = dxilConstF32(e->m, 2.0f);
      DxVal cu = dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_MUL, f2, dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_SUB, c0, f15, e->fp_fmf), e->fp_fmf);
      DxVal cv = dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_MUL, f2, dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_SUB, c1, f15, e->fp_fmf), e->fp_fmf);
      dxCubeFace(e, cube_face, cu, cv, dxilConstF32(e->m, 1.0f), &c0, &c1, &c2);
      off0 = off1 = off2 = u32_undef;
    }

    // Compute 2x2 quad finite-difference gradients before any dynamic view/sampler branch
    // so all 4 lanes of the quad participate in WaveReadLaneAt (matches MSL emit2.c compute_quad).
    // Uniform pixel samples keep native implicit LOD.
    DxVal tap[4] = { DX_VAL_NONE, DX_VAL_NONE, DX_VAL_NONE, DX_VAL_NONE };
    int ps_implicit = e->is_pixel && !is_gather && !md && !ml && !mlz;
    int use_quad_grad = (!e->is_pixel && !is_gather && !is_cmp && !md && !ml && !mlz && e->fn->uses_quads &&
                         (dim == 1u || dim == 2u || dim == 3u || dim == 5u));
    DxVal qdx0 = f32_undef, qdx1 = f32_undef, qdx2 = f32_undef;
    DxVal qdy0 = f32_undef, qdy1 = f32_undef, qdy2 = f32_undef;
    int samp_non_unif = is_dyn_samp && e->fn->insts[e->fn->def_inst[samp_v]].uni < V2_UNI_SIMD32;
    int pixel_grad = ps_implicit && (dyn_non_unif || samp_non_unif) && dim != 0 && dim != 4;
    if (pixel_grad && is_cmp) {
      // The MSC target lacks SampleCmpGrad. Use MSL sample_compare with gradients.
      dxFail(e, "divergent depth comparison requires MSL"); return;
    }
    if (pixel_grad) {
      DxVal coords[] = {c0,c1,c2};
      DxVal *gx[] = {&qdx0,&qdx1,&qdx2}, *gy[] = {&qdy0,&qdy1,&qdy2};
      for (unsigned g = 0; g < (dim == 2 || dim == 3 ? 3u : 2u); g++) {
        *gx[g] = dxCallUnaryF32(e, DXOP_DERIV_COARSEX, coords[g]);
        *gy[g] = dxCallUnaryF32(e, DXOP_DERIV_COARSEY, coords[g]);
      }
    }
    if (use_quad_grad) {
      DxVal lane = dxGetLaneIdx(e);
      DxVal q0 = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, lane, dxilConstI32(e->m, ~3u), 0u);
      DxVal q1 = dxilBinop(e->m, DX_TY_I32, DX_BIN_OR,  q0,   dxilConstI32(e->m, 1u), 0u);
      DxVal q2 = dxilBinop(e->m, DX_TY_I32, DX_BIN_OR,  q0,   dxilConstI32(e->m, 2u), 0u);
      DxVal coords[3] = { c0, c1, c2 };
      DxVal *dxp[3] = { &qdx0, &qdx1, &qdx2 };
      DxVal *dyp[3] = { &qdy0, &qdy1, &qdy2 };
      unsigned ng = (dim == 2u || dim == 3u) ? 3u : 2u;
      for (unsigned g = 0; g < ng; g++) {
        DxVal ci = dxFromF32(e, coords[g]);
        DxVal a0[3] = { dxilConstI32(e->m, DXOP_WAVE_READ_LANE), ci, q0 };
        DxVal a1[3] = { dxilConstI32(e->m, DXOP_WAVE_READ_LANE), ci, q1 };
        DxVal a2[3] = { dxilConstI32(e->m, DXOP_WAVE_READ_LANE), ci, q2 };
        DxVal v0 = dxAsF32(e, dxilCall(e->m, DX_FN_WAVE_READ_LANE_I32, a0, 3u));
        DxVal v1 = dxAsF32(e, dxilCall(e->m, DX_FN_WAVE_READ_LANE_I32, a1, 3u));
        DxVal v2 = dxAsF32(e, dxilCall(e->m, DX_FN_WAVE_READ_LANE_I32, a2, 3u));
        *dxp[g] = dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_SUB, v1, v0, e->fp_fmf);
        *dyp[g] = dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_SUB, v2, v0, e->fp_fmf);
      }
    }

    if ((pixel_grad || use_quad_grad) && biased) {
      DxVal scale = dxCallUnaryF32(e, DXOP_EXP, bias_val);
      DxVal *grad[] = {&qdx0,&qdx1,&qdx2,&qdy0,&qdy1,&qdy2};
      for (unsigned i = 0; i < 6; i++) if (*grad[i] != f32_undef)
        *grad[i] = dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_MUL, *grad[i], scale, e->fp_fmf);
    }

    // Match MSL emit2.c:1954-1960: when dynamic view row == 0 or dynamic sampler row == 0,
    // skip the sample/gather and return 0u (prevents sample_compare/white-border on dummyTex from returning 1.0f!).
    int need_dyn_guard = is_dyn_view || is_dyn_samp;
    uint32_t pre_bb = dxilCurBlock(e->m), ok_bb = pre_bb, out_bb = pre_bb;
    // Without a view the handle is that of the stand-in, without a sampler that of row 0, and both always exist. Compares and
    // gathers keep the branch, and so does a read that lanes are switched off for.
    DxVal straight = DX_VAL_NONE;
    if (need_dyn_guard && (dxLean() & LEAN_STRAIGHT) && !is_gather && !four && !is_cmp && (ps_implicit || dxExecAlways(e, exec_v, v2_bb))) {
      DxVal zero32 = dxilConstI32(e->m, 0u);
      if (is_dyn_view) straight = dxilCmp(e->m, DX_ICMP_NE, dxGetVal(e, view_v), zero32);
      if (is_dyn_samp) {
        DxVal scond = dxilCmp(e->m, DX_ICMP_NE, dxGetVal(e, samp_v), zero32);
        straight = is_dyn_view ? dxilBinop(e->m, DX_TY_I1, DX_BIN_AND, straight, scond, 0u) : scond;
        int s_non_unif = (e->fn->def_inst[samp_v] < e->fn->ninst && e->fn->insts[e->fn->def_inst[samp_v]].uni < V2_UNI_SIMD32);
        sh = dxGetDynSampHandle(e, dxGetVal(e, samp_v), 0, s_non_unif);
      }
      if (is_dyn_view) h = dxGetDynViewHandle(e, dxGetVal(e, view_v), DX_BIND_SRV, (uint8_t)dim, 0u, dyn_non_unif);
      need_dyn_guard = 0;
    }
    if (need_dyn_guard) {
      DxVal zero32 = dxilConstI32(e->m, 0u);
      DxVal gcond = is_dyn_view ? dxilCmp(e->m, DX_ICMP_NE, dxGetVal(e, view_v), zero32) : dxilConstI1(e->m, true);
      if (is_dyn_samp) {
        DxVal scond = dxilCmp(e->m, DX_ICMP_NE, dxGetVal(e, samp_v), zero32);
        gcond = is_dyn_view ? dxilBinop(e->m, DX_TY_I1, DX_BIN_AND, gcond, scond, 0u) : scond;
      }
      if (!ps_implicit && !dxExecAlways(e, exec_v, v2_bb)) {
        gcond = dxilBinop(e->m, DX_TY_I1, DX_BIN_AND, dxGetVal(e, exec_v), gcond, 0u);
      }
      ok_bb = dxilAddBlock(e->m);
      out_bb = dxilAddBlock(e->m);
      dxilCondBr(e->m, gcond, ok_bb, out_bb);
      dxilSetBlock(e->m, ok_bb);
      if (is_dyn_samp) {
        int s_non_unif = (e->fn->def_inst[samp_v] < e->fn->ninst && e->fn->insts[e->fn->def_inst[samp_v]].uni < V2_UNI_SIMD32);
        sh = dxGetDynSampHandle(e, dxGetVal(e, samp_v), is_cmp, s_non_unif);
      }
      if (is_dyn_view && (!is_gather || is_cmp)) {
        h = dxGetDynViewHandle(e, dxGetVal(e, view_v), DX_BIND_SRV, (uint8_t)dim, 0u, dyn_non_unif);
      }
    }

    if (is_gather) {
      unsigned ch = (dmask & 1u) ? 0u : (dmask & 2u) ? 1u : (dmask & 4u) ? 2u : 3u;
      DxVal parts[4];
      uint32_t val_bb = ok_bb;
      if (is_cmp) {
        DxVal ga[11] = { dxilConstI32(e->m, DXOP_TEX_GATHER_CMP), h, sh, c0, c1, c2, c3, off0, off1, dxilConstI32(e->m, ch), cmp_val };
        res = dxilCall(e->m, DX_FN_TEX_GATHER_CMP_F32, ga, 11u);
        for (unsigned k = 0; k < 4u; k++) parts[k] = dxFromF32(e, dxilExtract(e->m, DX_TY_FLOAT, res, k));
      } else if (is_dyn_view) {
        DxVal row = dxGetVal(e, view_v);
        DxVal vcls = (e->v_view_cls[view_v] != DX_VAL_NONE) ? e->v_view_cls[view_v] : dxilConstI32(e->m, 0u);
        uint32_t f_bb = dxilAddBlock(e->m), ni_bb = dxilAddBlock(e->m), u_bb = dxilAddBlock(e->m), i_bb = dxilAddBlock(e->m), cont_bb = dxilAddBlock(e->m);
        dxilCondBr(e->m, dxilCmp(e->m, DX_ICMP_EQ, vcls, dxilConstI32(e->m, 0u)), f_bb, ni_bb);
        DxVal vf[4], vu[4], vi[4];
        dxilSetBlock(e->m, f_bb);
        {
          DxVal hf = dxGetDynViewHandle(e, row, DX_BIND_SRV, (uint8_t)dim, 0u, dyn_non_unif);
          DxVal ga[10] = { dxilConstI32(e->m, DXOP_TEX_GATHER), hf, sh, c0, c1, c2, c3, off0, off1, dxilConstI32(e->m, ch) };
          DxVal rf = dxilCall(e->m, DX_FN_TEX_GATHER_F32, ga, 10u);
          for (unsigned k = 0; k < 4u; k++) vf[k] = dxFromF32(e, dxilExtract(e->m, DX_TY_FLOAT, rf, k));
          dxilBr(e->m, cont_bb);
        }
        dxilSetBlock(e->m, ni_bb);
        dxilCondBr(e->m, dxilCmp(e->m, DX_ICMP_EQ, vcls, dxilConstI32(e->m, 1u)), u_bb, i_bb);
        dxilSetBlock(e->m, u_bb);
        {
          DxVal hu = dxGetDynViewHandle(e, row, DX_BIND_SRV, (uint8_t)dim, 1u, dyn_non_unif);
          DxVal ga[10] = { dxilConstI32(e->m, DXOP_TEX_GATHER), hu, sh, c0, c1, c2, c3, off0, off1, dxilConstI32(e->m, ch) };
          DxVal ru = dxilCall(e->m, DX_FN_TEX_GATHER_I32, ga, 10u);
          for (unsigned k = 0; k < 4u; k++) vu[k] = dxilExtract(e->m, DX_TY_I32, ru, k);
          dxilBr(e->m, cont_bb);
        }
        dxilSetBlock(e->m, i_bb);
        {
          DxVal hi = dxGetDynViewHandle(e, row, DX_BIND_SRV, (uint8_t)dim, 2u, dyn_non_unif);
          DxVal ga[10] = { dxilConstI32(e->m, DXOP_TEX_GATHER), hi, sh, c0, c1, c2, c3, off0, off1, dxilConstI32(e->m, ch) };
          DxVal ri = dxilCall(e->m, DX_FN_TEX_GATHER_I32, ga, 10u);
          for (unsigned k = 0; k < 4u; k++) vi[k] = dxilExtract(e->m, DX_TY_I32, ri, k);
          dxilBr(e->m, cont_bb);
        }
        dxilSetBlock(e->m, cont_bb);
        val_bb = cont_bb;
        for (unsigned k = 0; k < 4u; k++) {
          DxVal phi = dxilPhi(e->m, DX_TY_I32);
          dxilPhiAdd(e->m, phi, vf[k], f_bb);
          dxilPhiAdd(e->m, phi, vu[k], u_bb);
          dxilPhiAdd(e->m, phi, vi[k], i_bb);
          parts[k] = phi;
        }
      } else if (defer_static_gather) {
        uint16_t uw = (v_bp == 0xfffeu) ? e->v_raw_uw[view_v] : 0xffffu;
        uint32_t off = (v_bp == 0xfffeu) ? e->v_raw_off[view_v] : 0u;
        uint32_t ridx = dxAllocResIdxEx(e, (uint16_t)v_bp, uw, off, DX_BIND_SRV, (uint8_t)dim, 3u);
        if (ridx == UINT32_MAX) return;
        if (e->abi->res_heap[ridx].comp_ty == 3u) {
          DxVal vcls = dxGetUserWord(e, 256u + ridx);
          uint32_t f_bb = dxilAddBlock(e->m), ni_bb = dxilAddBlock(e->m), u_bb = dxilAddBlock(e->m), i_bb = dxilAddBlock(e->m), cont_bb = dxilAddBlock(e->m);
          dxilCondBr(e->m, dxilCmp(e->m, DX_ICMP_EQ, vcls, dxilConstI32(e->m, 0u)), f_bb, ni_bb);
          DxVal vf[4], vu[4], vi[4];
          dxilSetBlock(e->m, f_bb);
          {
            DxVal hf = dxGetStaticTypedHandle(e, ridx, DX_BIND_SRV, (uint8_t)dim, 0u);
            DxVal ga[10] = { dxilConstI32(e->m, DXOP_TEX_GATHER), hf, sh, c0, c1, c2, c3, off0, off1, dxilConstI32(e->m, ch) };
            DxVal rf = dxilCall(e->m, DX_FN_TEX_GATHER_F32, ga, 10u);
            for (unsigned k = 0; k < 4u; k++) vf[k] = dxFromF32(e, dxilExtract(e->m, DX_TY_FLOAT, rf, k));
            dxilBr(e->m, cont_bb);
          }
          dxilSetBlock(e->m, ni_bb);
          dxilCondBr(e->m, dxilCmp(e->m, DX_ICMP_EQ, vcls, dxilConstI32(e->m, 1u)), u_bb, i_bb);
          dxilSetBlock(e->m, u_bb);
          {
            DxVal hu = dxGetStaticTypedHandle(e, ridx, DX_BIND_SRV, (uint8_t)dim, 1u);
            DxVal ga[10] = { dxilConstI32(e->m, DXOP_TEX_GATHER), hu, sh, c0, c1, c2, c3, off0, off1, dxilConstI32(e->m, ch) };
            DxVal ru = dxilCall(e->m, DX_FN_TEX_GATHER_I32, ga, 10u);
            for (unsigned k = 0; k < 4u; k++) vu[k] = dxilExtract(e->m, DX_TY_I32, ru, k);
            dxilBr(e->m, cont_bb);
          }
          dxilSetBlock(e->m, i_bb);
          {
            DxVal hi = dxGetStaticTypedHandle(e, ridx, DX_BIND_SRV, (uint8_t)dim, 2u);
            DxVal ga[10] = { dxilConstI32(e->m, DXOP_TEX_GATHER), hi, sh, c0, c1, c2, c3, off0, off1, dxilConstI32(e->m, ch) };
            DxVal ri = dxilCall(e->m, DX_FN_TEX_GATHER_I32, ga, 10u);
            for (unsigned k = 0; k < 4u; k++) vi[k] = dxilExtract(e->m, DX_TY_I32, ri, k);
            dxilBr(e->m, cont_bb);
          }
          dxilSetBlock(e->m, cont_bb);
          val_bb = cont_bb;
          for (unsigned k = 0; k < 4u; k++) {
            DxVal phi = dxilPhi(e->m, DX_TY_I32);
            dxilPhiAdd(e->m, phi, vf[k], f_bb);
            dxilPhiAdd(e->m, phi, vu[k], u_bb);
            dxilPhiAdd(e->m, phi, vi[k], i_bb);
            parts[k] = phi;
          }
        } else {
          h = dxGetViewHandle(e, view_v, DX_BIND_SRV, (uint8_t)dim, view_cls);
          if (e->failed) return;
          if (view_cls != 0u) {
            DxVal ga[10] = { dxilConstI32(e->m, DXOP_TEX_GATHER), h, sh, c0, c1, c2, c3, off0, off1, dxilConstI32(e->m, ch) };
            res = dxilCall(e->m, DX_FN_TEX_GATHER_I32, ga, 10u);
            for (unsigned k = 0; k < 4u; k++) parts[k] = dxilExtract(e->m, DX_TY_I32, res, k);
          } else {
            DxVal ga[10] = { dxilConstI32(e->m, DXOP_TEX_GATHER), h, sh, c0, c1, c2, c3, off0, off1, dxilConstI32(e->m, ch) };
            res = dxilCall(e->m, DX_FN_TEX_GATHER_F32, ga, 10u);
            for (unsigned k = 0; k < 4u; k++) parts[k] = dxFromF32(e, dxilExtract(e->m, DX_TY_FLOAT, res, k));
          }
        }
      } else {
        if (view_cls != 0u) {
          DxVal ga[10] = { dxilConstI32(e->m, DXOP_TEX_GATHER), h, sh, c0, c1, c2, c3, off0, off1, dxilConstI32(e->m, ch) };
          res = dxilCall(e->m, DX_FN_TEX_GATHER_I32, ga, 10u);
          for (unsigned k = 0; k < 4u; k++) parts[k] = dxilExtract(e->m, DX_TY_I32, res, k);
        } else {
          DxVal ga[10] = { dxilConstI32(e->m, DXOP_TEX_GATHER), h, sh, c0, c1, c2, c3, off0, off1, dxilConstI32(e->m, ch) };
          res = dxilCall(e->m, DX_FN_TEX_GATHER_F32, ga, 10u);
          for (unsigned k = 0; k < 4u; k++) parts[k] = dxFromF32(e, dxilExtract(e->m, DX_TY_FLOAT, res, k));
        }
      }
      if (need_dyn_guard) {
        dxilBr(e->m, out_bb);
        dxilSetBlock(e->m, out_bb);
        e->blk_exit[v2_bb] = out_bb;
        DxVal z32 = dxilConstI32(e->m, 0u);
        for (unsigned k = 0; k < 4u; k++) {
          DxVal phi = dxilPhi(e->m, DX_TY_I32);
          dxilPhiAdd(e->m, phi, z32, pre_bb);
          dxilPhiAdd(e->m, phi, parts[k], val_bb);
          parts[k] = phi;
        }
      } else {
        e->blk_exit[v2_bb] = val_bb;
      }
      dxSetMultiRes(e, in->dst, parts, 4u);
      return;
    } else if (is_cmp) {
      if (ps_implicit) {
        DxVal sa[12] = { dxilConstI32(e->m, DXOP_SAMPLE_CMP), h, sh, c0, c1, c2, c3, off0, off1, off2, cmp_val, clamp_val };
        res = dxilCall(e->m, DX_FN_SAMPLE_CMP_F32, sa, 12u);
      } else {
        DxVal sa[11] = { dxilConstI32(e->m, DXOP_SAMPLE_CMP_LZ), h, sh, c0, c1, c2, c3, off0, off1, off2, cmp_val };
        res = dxilCall(e->m, DX_FN_SAMPLE_CMP_LZ_F32, sa, 11u);
      }
    } else if (md) {
      DxVal dx0, dx1, dx2, dy0, dy1, dy2;
      if (dim == 3u) {
        DxVal f2 = dxilConstF32(e->m, 2.0f), f0 = dxilConstF32(e->m, 0.0f);
        DxVal gx0 = dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_MUL, f2, dxAsF32(e, dxGetVal(e, e->fn->args[addr_base + d_idx])), e->fp_fmf);
        DxVal gx1 = dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_MUL, f2, dxAsF32(e, dxGetVal(e, e->fn->args[addr_base + d_idx + 1u])), e->fp_fmf);
        DxVal gy0 = dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_MUL, f2, dxAsF32(e, dxGetVal(e, e->fn->args[addr_base + d_idx + 2u])), e->fp_fmf);
        DxVal gy1 = dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_MUL, f2, dxAsF32(e, dxGetVal(e, e->fn->args[addr_base + d_idx + 3u])), e->fp_fmf);
        dxCubeFace(e, cube_face, gx0, gx1, f0, &dx0, &dx1, &dx2);
        dxCubeFace(e, cube_face, gy0, gy1, f0, &dy0, &dy1, &dy2);
      } else {
        dx0 = dxAsF32(e, dxGetVal(e, e->fn->args[addr_base + d_idx]));
        dx1 = (dim == 0u || dim == 4u) ? f32_undef : dxAsF32(e, dxGetVal(e, e->fn->args[addr_base + d_idx + 1u]));
        dx2 = (dim == 2u) ? dxAsF32(e, dxGetVal(e, e->fn->args[addr_base + d_idx + 2u])) : f32_undef;
        unsigned dy_off = (dim == 0u || dim == 4u) ? 1u : (dim == 2u) ? 3u : 2u;
        dy0 = dxAsF32(e, dxGetVal(e, e->fn->args[addr_base + d_idx + dy_off]));
        dy1 = (dim == 0u || dim == 4u) ? f32_undef : dxAsF32(e, dxGetVal(e, e->fn->args[addr_base + d_idx + dy_off + 1u]));
        dy2 = (dim == 2u) ? dxAsF32(e, dxGetVal(e, e->fn->args[addr_base + d_idx + dy_off + 2u])) : f32_undef;
      }
      if (biased) {
        DxVal scale = dxCallUnaryF32(e, DXOP_EXP, bias_val);
        DxVal *grad[] = {&dx0,&dx1,&dx2,&dy0,&dy1,&dy2};
        for (unsigned i = 0; i < 6; i++) if (*grad[i] != f32_undef)
          *grad[i] = dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_MUL, *grad[i], scale, e->fp_fmf);
      }
      DxVal sa[17] = { dxilConstI32(e->m, DXOP_SAMPLE_GRAD), h, sh, c0, c1, c2, c3, off0, off1, off2, dx0, dx1, dx2, dy0, dy1, dy2, clamp_val };
      res = dxilCall(e->m, DX_FN_SAMPLE_GRAD_F32, sa, 17u);
    } else if (ps_implicit && !pixel_grad) {
      if (biased) {
        DxVal sa[12] = { dxilConstI32(e->m, DXOP_SAMPLE_BIAS), h, sh, c0, c1, c2, c3, off0, off1, off2, bias_val, clamp_val };
        res = dxilCall(e->m, DX_FN_SAMPLE_BIAS_F32, sa, 12u);
      } else {
        DxVal sa[11] = { dxilConstI32(e->m, DXOP_SAMPLE), h, sh, c0, c1, c2, c3, off0, off1, off2, clamp_val };
        res = dxilCall(e->m, DX_FN_SAMPLE_F32, sa, 11u);
      }
    } else if (use_quad_grad || pixel_grad) {
      DxVal sa[17] = { dxilConstI32(e->m, DXOP_SAMPLE_GRAD), h, sh, c0, c1, c2, c3, off0, off1, off2,
                       qdx0, qdx1, qdx2, qdy0, qdy1, qdy2, clamp_val };
      res = dxilCall(e->m, DX_FN_SAMPLE_GRAD_F32, sa, 17u);
    } else {
      DxVal lod = ml ? dxImgCo(e, addr_base, at, ncoord, a16, 1) : dxilConstF32(e->m, 0.0f);
      (void)mlz;
      if (four) dxGatherAt(e, h, sh, c0, c1, lod, mo ? off0 : DX_VAL_NONE, off1, dmask, tap);
      else {
        DxVal sa[11] = { dxilConstI32(e->m, DXOP_SAMPLE_LEVEL), h, sh, c0, c1, c2, c3, off0, off1, off2, lod };
        res = dxilCall(e->m, DX_FN_SAMPLE_LEVEL_F32, sa, 11u);
      }
    }

    DxVal sparts[4];
    uint8_t nsp = 0u;
    DxVal z32 = dxilConstI32(e->m, 0u);
    if (four) for (; nsp < 4u; nsp++) sparts[nsp] = tap[nsp];
    else for (unsigned ch = 0; ch < 4u; ch++) {
      if ((dmask >> ch) & 1u) {
        sparts[nsp++] = (is_cmp && ch > 0u) ? z32 : dxFromF32(e, dxilExtract(e->m, DX_TY_FLOAT, res, ch));
      }
    }
    if (straight != DX_VAL_NONE && !zero_stays)
      for (uint8_t k = 0; k < nsp; k++) sparts[k] = dxilSelect(e->m, DX_TY_I32, straight, sparts[k], z32);
    if (need_dyn_guard) {
      dxilBr(e->m, out_bb);
      dxilSetBlock(e->m, out_bb);
      e->blk_exit[v2_bb] = out_bb;
      for (uint8_t k = 0; k < nsp; k++) {
        DxVal phi = dxilPhi(e->m, DX_TY_I32);
        dxilPhiAdd(e->m, phi, z32, pre_bb);
        dxilPhiAdd(e->m, phi, sparts[k], ok_bb);
        sparts[k] = phi;
      }
    }
    if (d16) nsp = dxPackImage16(e, in, sparts, nsp, DX_VAL_NONE);
    if (nsp) dxSetMultiRes(e, in->dst, sparts, nsp);
    return;
  } else {
    dxFail(e, "IMG unsupported op %s", nm);
    return;
  }

  // Unpack dmask channels from ResRet.{f32,i32}
  DxVal parts[4];
  uint8_t np = 0u;
  for (unsigned ch = 0; ch < 4u; ch++) {
    if ((dmask >> ch) & 1u) {
      if (is_load && view_cls != 0u)
        parts[np++] = dxilExtract(e->m, DX_TY_I32, res, ch);
      else
        parts[np++] = dxFromF32(e, dxilExtract(e->m, DX_TY_FLOAT, res, ch));
    }
  }
  if (d16 && is_load) np = dxPackImage16(e, in, parts, np, view_cls ? dxilConstI32(e->m, view_cls) : DX_VAL_NONE);
  if (np) dxSetMultiRes(e, in->dst, parts, np);
}

// Same format layout and selectors as formats.metal. Fetch descriptors
// through the guest window, including GPU-generated vertex-buffer tables.
static DxVal dxFetchChannel(DxEmit *e, DxVal raw, DxVal bits, DxVal num, DxVal missing) {
  DxilMod *m = e->m;
  DxVal z = dxilConstI32(m, 0), one = dxilConstI32(m, 1);
  DxVal empty = dxilCmp(m, DX_ICMP_EQ, bits, z);
  // Shift by 0..31 even for absent components and native dwords.
  DxVal sh = dxilBinop(m, DX_TY_I32, DX_BIN_AND, dxilBinop(m, DX_TY_I32, DX_BIN_SUB, z, bits, 0),
                       dxilConstI32(m, 31), 0);
  DxVal top = dxilBinop(m, DX_TY_I32, DX_BIN_LSHR, dxilConstI32(m, ~0u), sh, 0);
  DxVal u = dxilBinop(m, DX_TY_I32, DX_BIN_AND, raw, top, 0);
  DxVal s = dxilBinop(m, DX_TY_I32, DX_BIN_ASHR, dxilBinop(m, DX_TY_I32, DX_BIN_SHL, u, sh, 0), sh, 0);
  DxVal sign = dxilBinop(m, DX_TY_I32, DX_BIN_AND, num, one, 0);
  DxVal signed_num = dxilCmp(m, DX_ICMP_NE, sign, z);
  DxVal val = dxilSelect(m, DX_TY_I32, signed_num, s, u);
  DxVal x = dxilSelect(m, DX_TY_FLOAT, signed_num, dxilCast(m, DX_TY_FLOAT, DX_CAST_SITOFP, s),
                      dxilCast(m, DX_TY_FLOAT, DX_CAST_UITOFP, u));
  DxVal d = dxilCast(m, DX_TY_FLOAT, DX_CAST_UITOFP, dxilBinop(m, DX_TY_I32, DX_BIN_LSHR, top, sign, 0));
  DxVal r = dxilBinop(m, DX_TY_FLOAT, DX_BIN_SDIV, dxilConstF32(m, 1), d, 0);
  DxVal q = dxilBinop(m, DX_TY_FLOAT, DX_BIN_MUL, x, r, 0);
  DxVal err = dxCallTerF32(e, DXOP_FMA, q, dxilBinop(m, DX_TY_FLOAT, DX_BIN_SUB, dxilConstF32(m, 0), d, 0), x);
  DxVal norm = dxCallBinF32(e, DXOP_FMAX, dxCallTerF32(e, DXOP_FMA, err, r, q), dxilConstF32(m, -1));
  // Unsigned 10/11-bit float has the half exponent and fewer mantissa bits.
  DxVal hs = dxilSelect(m, DX_TY_I32, dxilCmp(m, DX_ICMP_EQ, bits, dxilConstI32(m, 10)), dxilConstI32(m, 5),
              dxilSelect(m, DX_TY_I32, dxilCmp(m, DX_ICMP_EQ, bits, dxilConstI32(m, 11)), dxilConstI32(m, 4), z));
  DxVal hw = dxilBinop(m, DX_TY_I32, DX_BIN_SHL, u, hs, 0);
  DxVal half = dxilCast(m, DX_TY_HALF, DX_CAST_BITCAST, dxilCast(m, DX_TY_I16, DX_CAST_TRUNC, hw));
  DxVal fp = dxilSelect(m, DX_TY_I32, dxilCmp(m, DX_ICMP_EQ, bits, dxilConstI32(m, 32)),
                       u, dxFromF32(e, dxilCast(m, DX_TY_FLOAT, DX_CAST_FPEXT, half)));
  // Preserve the payload of small-format NaNs, including the quiet bit.
  DxVal small = dxilCmp(m, DX_ICMP_NE, hs, z);
  DxVal special = dxilCmp(m, DX_ICMP_UGE, hw, dxilConstI32(m, 0x7c00));
  DxVal payload = dxilBinop(m, DX_TY_I32, DX_BIN_SHL, hw, dxilConstI32(m, 13), 0);
  fp = dxilSelect(m, DX_TY_I32, dxilBinop(m, DX_TY_I1, DX_BIN_AND, small, special, 0),
                  dxilBinop(m, DX_TY_I32, DX_BIN_OR, payload, dxilConstI32(m, 0x70000000), 0), fp);
  DxVal v = dxilSelect(m, DX_TY_I32, dxilCmp(m, DX_ICMP_EQ, num, dxilConstI32(m, 6)), fp, val);
  v = dxilSelect(m, DX_TY_I32, dxilCmp(m, DX_ICMP_ULT, num, dxilConstI32(m, 4)), dxFromF32(e, x), v);
  v = dxilSelect(m, DX_TY_I32, dxilCmp(m, DX_ICMP_ULT, num, dxilConstI32(m, 2)), dxFromF32(e, norm), v);
  return dxilSelect(m, DX_TY_I32, empty, missing, v);
}

static void dxFetchElement(DxEmit *e, const DxVal w[4], DxVal idx, DxVal active, DxVal out[4]) {
  DxilMod *m = e->m;
  DxVal z = dxilConstI32(m, 0);
  DxBufInfo b = dxDecodeBufDesc(e, w, idx, z, z, 0);
  DxVal fmt = dxilBinop(m, DX_TY_I32, DX_BIN_AND,
                        dxilBinop(m, DX_TY_I32, DX_BIN_LSHR, w[3], dxilConstI32(m, 12), 0), dxilConstI32(m, 127), 0);
  // [first,last], number-class bias, bytes, component widths.
  static const uint8_t formats[][8] = {
    {1,6,1,1,8}, {7,13,7,2,16}, {14,19,14,2,8,8}, {20,22,16,4,32},
    {23,29,23,4,16,16}, {36,36,30,4,11,11,10}, {43,43,37,4,10,11,11},
    {44,45,44,4,2,10,10,10}, {48,49,44,4,2,10,10,10}, {50,55,50,4,10,10,10,2},
    {56,61,56,4,8,8,8,8}, {62,64,58,8,32,32}, {65,71,65,8,16,16,16,16},
    {72,74,68,12,32,32,32}, {75,77,71,16,32,32,32,32},
  };
  DxVal layout = z, bias = z;
  for (unsigned i = 0; i < sizeof formats / sizeof *formats; ++i) {
    const uint8_t *f = formats[i];
    DxVal off = dxilBinop(m, DX_TY_I32, DX_BIN_SUB, fmt, dxilConstI32(m, f[0]), 0);
    DxVal match = dxilCmp(m, DX_ICMP_ULE, off, dxilConstI32(m, f[1]-f[0]));
    uint32_t l = f[3] << 24;
    for (unsigned k = 0; k < 4; ++k) l |= f[4+k] << (6*k);
    layout = dxilSelect(m, DX_TY_I32, match, dxilConstI32(m, l), layout);
    bias = dxilSelect(m, DX_TY_I32, match, dxilConstI32(m, f[2]), bias);
  }
  DxVal size = dxilBinop(m, DX_TY_I32, DX_BIN_LSHR, layout, dxilConstI32(m, 24), 0);
  DxVal num = dxilBinop(m, DX_TY_I32, DX_BIN_SUB, fmt, bias, 0);
  DxVal whole = dxilCmp(m, DX_ICMP_ULT, dxilBinop(m, DX_TY_I32, DX_BIN_SUB, num, dxilConstI32(m, 4), 0), dxilConstI32(m, 2));
  DxVal one = dxilSelect(m, DX_TY_I32, whole, dxilConstI32(m, 1), dxilConstI32(m, 0x3f800000));
  DxVal fits = dxilBinop(m, DX_TY_I1, DX_BIN_OR, b.first, dxilCmp(m, DX_ICMP_ULE, size, b.room), 0);
  DxVal valid = dxilBinop(m, DX_TY_I1, DX_BIN_AND, active, fits, 0);
  DxVal raw[4], v[4], shift = z;
  for (unsigned k = 0; k < 4; ++k) {
    DxVal add = dxilBinop(m, DX_TY_I32, DX_BIN_MUL, b.step, dxilConstI32(m, k), 0);
    DxVal at = dxilBinop(m, DX_TY_I64, DX_BIN_ADD, b.at64, dxilCast(m, DX_TY_I64, DX_CAST_ZEXT, add), 0);
    DxVal read = dxilBinop(m, DX_TY_I1, DX_BIN_AND, valid, dxilCmp(m, DX_ICMP_UGT, size, dxilConstI32(m, 4*k)), 0);
    dxGuestRawLoad(e, dxilSelect(m, DX_TY_I64, read, at, dxilConstI64(m, 0)), 1, 1, &raw[k]);
  }
  DxVal lo = dxilCast(m, DX_TY_I32, DX_CAST_TRUNC, b.at64);
  DxVal sub = dxilSelect(m, DX_TY_I32, dxilCmp(m, DX_ICMP_EQ, size, dxilConstI32(m, 1)), dxilConstI32(m, 3),
              dxilSelect(m, DX_TY_I32, dxilCmp(m, DX_ICMP_EQ, size, dxilConstI32(m, 2)), dxilConstI32(m, 2), z));
  sub = dxilBinop(m, DX_TY_I32, DX_BIN_SHL, dxilBinop(m, DX_TY_I32, DX_BIN_AND, lo, sub, 0), dxilConstI32(m, 3), 0);
  raw[0] = dxilBinop(m, DX_TY_I32, DX_BIN_LSHR, raw[0], sub, 0);
  for (unsigned k = 0; k < 4; ++k) {
    DxVal bits = dxilBinop(m, DX_TY_I32, DX_BIN_AND, dxilBinop(m, DX_TY_I32, DX_BIN_LSHR, layout, dxilConstI32(m, 6*k), 0), dxilConstI32(m, 63), 0);
    DxVal word = raw[0];
    for (unsigned j = 1; j <= k; ++j)
      word = dxilSelect(m, DX_TY_I32, dxilCmp(m, DX_ICMP_UGE, shift, dxilConstI32(m, 32*j)), raw[j], word);
    DxVal pos = dxilBinop(m, DX_TY_I32, DX_BIN_AND, shift, dxilConstI32(m, 31), 0);
    DxVal bits_k = dxilBinop(m, DX_TY_I32, DX_BIN_LSHR, word, pos, 0);
    DxVal chan = dxFetchChannel(e, bits_k, bits, num, k == 3 ? one : z);
    // g_fetch zeroes unavailable data before applying constant selectors.
    v[k] = dxilSelect(m, DX_TY_I32, dxilBinop(m, DX_TY_I1, DX_BIN_AND, fits,
                      dxilCmp(m, DX_ICMP_NE, size, z), 0), chan, z);
    shift = dxilBinop(m, DX_TY_I32, DX_BIN_ADD, shift, bits, 0);
  }
  for (unsigned k = 0; k < 4; ++k) {
    DxVal sel = dxilBinop(m, DX_TY_I32, DX_BIN_AND, dxilBinop(m, DX_TY_I32, DX_BIN_LSHR, w[3], dxilConstI32(m, 3*k), 0), dxilConstI32(m, 7), 0);
    DxVal x = dxilSelect(m, DX_TY_I32, dxilCmp(m, DX_ICMP_EQ, sel, dxilConstI32(m, 1)), one, z);
    for (unsigned j = 0; j < 4; ++j)
      x = dxilSelect(m, DX_TY_I32, dxilCmp(m, DX_ICMP_EQ, sel, dxilConstI32(m, j+4)), v[j], x);
    out[k] = dxilSelect(m, DX_TY_I32, active, x, z);
  }
}

static void dxVertexFetch(DxEmit *e, const V2Inst *in) {
  DxilMod *m = e->m;
  const C *c = e->fn->c;
  const gpuProgram *p = c->p;
  const V2Val *a = &e->fn->args[in->arg_off];
  if (p->stage != GPU_VERTEX || in->nargs != 3 || !in->aux0 || in->aux0 > 64) {
    dxFail(e, "vertex fetch shape"); return;
  }
  dxilAddSfi0(m, DX_SFI_INT64_OPS | DX_SFI_NATIVE_16BIT);
  DxVal z = dxilConstI32(m, 0), nil = dxilConstI64(m, 0);
  DxVal lo = dxilCast(m, DX_TY_I64, DX_CAST_ZEXT, dxGetVal(e, a[0]));
  DxVal hi = dxilCast(m, DX_TY_I64, DX_CAST_ZEXT, dxGetVal(e, a[1]));
  DxVal table = dxilBinop(m, DX_TY_I64, DX_BIN_OR, lo, dxilBinop(m, DX_TY_I64, DX_BIN_SHL, hi, dxilConstI64(m, 32), 0), 0);
  DxVal exec = dxGetVal(e, a[2]);
  DxVal active = dxilBinop(m, DX_TY_I1, DX_BIN_AND, exec, dxilCmp(m, DX_ICMP_NE, table, nil), 0);
  // A bounded view of the draw's two base words, direct or indirect.
  e->abi->flags |= DXIL_ABI_F_VERTEX_FETCH;
  DxVal h = dxGetResHandle(e, 0xffffu, DX_BIND_VS_BASES, 0, 0);
  DxVal args[] = {dxilConstI32(m, DXOP_RAW_BUF_LOAD), h, z, dxilConstUndef(m, DX_TY_I32),
                  dxilConstI8(m, 3), dxilConstI32(m, 4)};
  DxVal bases = dxilCall(m, DX_FN_RAW_BUF_LOAD_I32, args, 6);
  DxVal vertex = dxilBinop(m, DX_TY_I32, DX_BIN_ADD, e->vs_id[0], dxilExtract(m, DX_TY_I32, bases, 0), 0);
  DxVal first = dxilExtract(m, DX_TY_I32, bases, 1);
  DxVal parts[64];
  unsigned n = 0;
  for (unsigned k = 0; k < p->nvfetch; ++k) {
    unsigned row = p->vfetch[k].row;
    int mapped = c->hasVfetchMap && row < 32;
    unsigned slot = mapped ? c->vfetchSlot[row] : row;
    DxVal v[4] = {z, z, z, dxilSelect(m, DX_TY_I32, exec, dxilConstI32(m, 0x3f800000), z)};
    if (slot != 0xff && (p->vfetch[k].mask & 15u)) {
      DxVal idx = vertex;
      if (mapped && c->vfetchInst[row]) {
        unsigned step = c->vfetchStep[row];
        idx = first;
        if (step) idx = dxilBinop(m, DX_TY_I32, DX_BIN_ADD, first,
                                 dxilBinop(m, DX_TY_I32, DX_BIN_UDIV, e->vs_id[1], dxilConstI32(m, step), 0), 0);
      }
      DxVal at = dxilBinop(m, DX_TY_I64, DX_BIN_ADD, table, dxilConstI64(m, 16ull * slot), 0);
      DxVal w[4];
      dxGuestRawLoad(e, dxilSelect(m, DX_TY_I64, active, at, nil), 4, 1, w);
      dxFetchElement(e, w, idx, active, v);
    }
    for (unsigned j = 0; j < 4; ++j) if ((p->vfetch[k].mask >> j & 1u) && p->vfetch[k].vgpr + j < 256u) {
      if (n >= in->aux0) { dxFail(e, "vertex fetch overflow"); return; }
      parts[n++] = v[j];
    }
  }
  if (n != in->aux0) { dxFail(e, "vertex fetch count"); return; }
  dxSetMultiRes(e, in->dst, parts, n);
}

static void dxBvhLoadU4(DxEmit *e, DxVal h, DxVal boff, uint32_t disp, DxVal out[4]) {
  DxVal off = disp ? dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, boff, dxilConstI32(e->m, disp), 0u) : boff;
  DxVal u = dxilConstUndef(e->m, DX_TY_I32);
  DxVal a[6] = { dxilConstI32(e->m, DXOP_RAW_BUF_LOAD), h, off, u, dxilConstI8(e->m, 0xfu), dxilConstI32(e->m, 16u) };
  DxVal r = dxilCall(e->m, DX_FN_RAW_BUF_LOAD_I32, a, 6u);
  for (unsigned k = 0; k < 4u; k++) out[k] = dxilExtract(e->m, DX_TY_I32, r, k);
}

static DxVal dxBvhSlab(DxEmit *e, const DxVal lo[3], const DxVal hi[3],
                       const DxVal orig[3], const DxVal inv_dir[3], DxVal tmax_in, DxVal *tmin_out) {
  DxVal l[3], h[3];
  for (unsigned k = 0; k < 3u; k++) {
    DxVal t0 = dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_MUL, dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_SUB, lo[k], orig[k], 0u), inv_dir[k], 0u);
    DxVal t1 = dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_MUL, dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_SUB, hi[k], orig[k], 0u), inv_dir[k], 0u);
    l[k] = dxCallBinF32(e, DXOP_FMIN, t0, t1);
    h[k] = dxCallBinF32(e, DXOP_FMAX, t0, t1);
  }
  DxVal lmax = dxCallBinF32(e, DXOP_FMAX, dxCallBinF32(e, DXOP_FMAX, l[0], l[1]), l[2]);
  DxVal tmin = dxCallBinF32(e, DXOP_FMAX, lmax, dxilConstF32(e->m, 0.0f));
  DxVal hmin = dxCallBinF32(e, DXOP_FMIN, dxCallBinF32(e, DXOP_FMIN, h[0], h[1]), h[2]);
  DxVal tmax = dxCallBinF32(e, DXOP_FMIN, hmin, tmax_in);
  *tmin_out = tmin;
  return dxilCmp(e->m, DX_FCMP_OLE, tmin, tmax);
}

static void dxBvhCross(DxEmit *e, const DxVal a[3], const DxVal b[3], DxVal out[3]) {
  out[0] = dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_SUB,
                     dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_MUL, a[1], b[2], 0u),
                     dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_MUL, a[2], b[1], 0u), 0u);
  out[1] = dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_SUB,
                     dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_MUL, a[2], b[0], 0u),
                     dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_MUL, a[0], b[2], 0u), 0u);
  out[2] = dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_SUB,
                     dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_MUL, a[0], b[1], 0u),
                     dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_MUL, a[1], b[0], 0u), 0u);
}

static DxVal dxBvhDot(DxEmit *e, const DxVal a[3], const DxVal b[3]) {
  DxVal p0 = dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_MUL, a[0], b[0], 0u);
  DxVal p1 = dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_MUL, a[1], b[1], 0u);
  DxVal p2 = dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_MUL, a[2], b[2], 0u);
  return dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_ADD, dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_ADD, p0, p1, 0u), p2, 0u);
}

static void dxBvhTestBox(DxEmit *e, DxVal ch, const DxVal lo[3], const DxVal hi[3],
                         const DxVal orig[3], const DxVal inv_dir[3], DxVal tmax_in,
                         DxVal ffff, DxVal finf, DxVal *out_ch, DxVal *out_td, DxVal *out_hit) {
  DxVal valid = dxilCmp(e->m, DX_ICMP_NE, ch, ffff);
  for (unsigned k = 0; k < 3u; k++)
    valid = dxilBinop(e->m, DX_TY_I1, DX_BIN_AND, valid, dxilCmp(e->m, DX_FCMP_OLE, lo[k], hi[k]), 0u);
  DxVal tmin = finf;
  DxVal hit = dxilBinop(e->m, DX_TY_I1, DX_BIN_AND, valid, dxBvhSlab(e, lo, hi, orig, inv_dir, tmax_in, &tmin), 0u);
  *out_ch = dxilSelect(e->m, DX_TY_I32, hit, ch, ffff);
  *out_td = dxilSelect(e->m, DX_TY_FLOAT, hit, tmin, finf);
  *out_hit = hit;
}

static void dxEmitBvhIntersect(DxEmit *e, const V2Inst *in, uint32_t v2_bb) {
  int is64 = (in->aux0 & 1u) != 0u;
  unsigned dmask = (in->aux0 >> 8) & 0xfu;
  unsigned nch = in->aux1;
  unsigned b = is64 ? 4u : 3u;
  if (in->nargs < b + 11u) { dxFail(e, "BVH bad args %u", in->nargs); return; }
  if (nch == 0u) return;

  const V2Val *av = e->fn->args + in->arg_off;
  dxilAddSfi0(e->m, DX_SFI_INT64_OPS | DX_SFI_RES_HEAP_INDEXING);

  DxVal rs0 = dxGetVal(e, av[0]);
  DxVal rs1 = dxGetVal(e, av[1]);
  DxVal np_lo = dxGetVal(e, av[2]);
  DxVal np_hi = is64 ? dxGetVal(e, av[3]) : dxilConstI32(e->m, 0u);
  DxVal tmax_in = dxAsF32(e, dxGetVal(e, av[b]));
  DxVal orig[3], dir[3], inv_dir[3];
  for (unsigned k = 0; k < 3u; k++) {
    orig[k]    = dxAsF32(e, dxGetVal(e, av[b + 1u + k]));
    dir[k]     = dxAsF32(e, dxGetVal(e, av[b + 4u + k]));
    inv_dir[k] = dxAsF32(e, dxGetVal(e, av[b + 7u + k]));
  }
  V2Val ev = av[in->nargs - 1u];
  int exec_always = dxExecAlways(e, ev, v2_bb);

  DxVal c0 = dxilConstI32(e->m, 0u);
  DxVal ffff = dxilConstI32(e->m, 0xffffffffu);
  DxVal fz = dxilConstF32(e->m, 0.0f);
  DxVal finf = dxilConstF32Bits(e->m, 0x7f800000u);
  DxVal tri_miss[4] = { dxilConstI32(e->m, 0x7f800000u), dxilConstI32(e->m, 0x3f800000u), c0, c0 };

  uint32_t pre_bb = dxilCurBlock(e->m);
  uint32_t work_bb = pre_bb;
  uint32_t done_bb = dxilAddBlock(e->m);

  if (!exec_always) {
    work_bb = dxilAddBlock(e->m);
    dxilCondBr(e->m, dxGetVal(e, ev), work_bb, done_bb);
    dxilSetBlock(e->m, work_bb);
  }

  // Decode base, sort flag, node_ptr, ntype, guest address & 1 GiB band.
  DxVal base_hi = dxilBinop(e->m, DX_TY_I64, DX_BIN_SHL,
                            dxilCast(e->m, DX_TY_I64, DX_CAST_ZEXT, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, rs1, dxilConstI32(e->m, 0xffu), 0u)),
                            dxilConstI64(e->m, 40ull), 0u);
  DxVal base_lo = dxilBinop(e->m, DX_TY_I64, DX_BIN_SHL, dxilCast(e->m, DX_TY_I64, DX_CAST_ZEXT, rs0), dxilConstI64(e->m, 8ull), 0u);
  DxVal base64 = dxilBinop(e->m, DX_TY_I64, DX_BIN_OR, base_hi, base_lo, 0u);
  DxVal sort_f = dxilCmp(e->m, DX_ICMP_NE, dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, rs1, dxilConstI32(e->m, 31u), 0u), c0);

  DxVal np64 = dxilCast(e->m, DX_TY_I64, DX_CAST_ZEXT, np_lo);
  if (is64) {
    DxVal hi64 = dxilBinop(e->m, DX_TY_I64, DX_BIN_SHL, dxilCast(e->m, DX_TY_I64, DX_CAST_ZEXT, np_hi), dxilConstI64(e->m, 32ull), 0u);
    np64 = dxilBinop(e->m, DX_TY_I64, DX_BIN_OR, np64, hi64, 0u);
  }
  DxVal ntype = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, np_lo, dxilConstI32(e->m, 7u), 0u);
  DxVal valid_type = dxilCmp(e->m, DX_ICMP_ULT, ntype, dxilConstI32(e->m, 6u));
  DxVal is_tri = dxilCmp(e->m, DX_ICMP_ULT, ntype, dxilConstI32(e->m, 4u));
  DxVal node_off = dxilBinop(e->m, DX_TY_I64, DX_BIN_SHL, dxilBinop(e->m, DX_TY_I64, DX_BIN_AND, np64, dxilConstI64(e->m, ~7ull), 0u), dxilConstI64(e->m, 3ull), 0u);
  DxVal addr = dxilBinop(e->m, DX_TY_I64, DX_BIN_AND, dxilBinop(e->m, DX_TY_I64, DX_BIN_ADD, base64, node_off, 0u), dxilConstI64(e->m, 0xffffffffffull), 0u);
  DxVal band = dxilCast(e->m, DX_TY_I32, DX_CAST_TRUNC, dxilBinop(e->m, DX_TY_I64, DX_BIN_LSHR, addr, dxilConstI64(e->m, 30ull), 0u));
  DxVal valid_all = dxilBinop(e->m, DX_TY_I1, DX_BIN_AND, valid_type, dxilCmp(e->m, DX_ICMP_UGE, band, dxilConstI32(e->m, 4u)), 0u);

  uint32_t load_bb = dxilAddBlock(e->m);
  uint32_t invalid_bb = dxilAddBlock(e->m);
  dxilCondBr(e->m, valid_all, load_bb, invalid_bb);

  // Invalid type (>=6) or band (<4)
  dxilSetBlock(e->m, invalid_bb);
  DxVal ret_tri_miss = dxilBinop(e->m, DX_TY_I1, DX_BIN_AND, valid_type, is_tri, 0u);
  DxVal inv_res[4];
  for (unsigned k = 0; k < 4u; k++) inv_res[k] = dxilSelect(e->m, DX_TY_I32, ret_tri_miss, tri_miss[k], ffff);
  dxilBr(e->m, done_bb);

  // Valid node: resolve band handle once and load p4[0]
  dxilSetBlock(e->m, load_bb);
  DxVal boff = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxilCast(e->m, DX_TY_I32, DX_CAST_TRUNC, addr), dxilConstI32(e->m, 0x3fffffffu), 0u);
  DxVal hidx = dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, dxGetBandBase(e), band, 0u);
  DxVal ch_args[4] = { dxilConstI32(e->m, DXOP_CREATE_HANDLE_HEAP), hidx, dxilConstI1(e->m, false), dxilConstI1(e->m, true) };
  DxVal h0 = dxilCall(e->m, DX_FN_CREATE_HANDLE_HEAP, ch_args, 4u);
  DxVal ah_args[3] = { dxilConstI32(e->m, DXOP_ANNOTATE_HANDLE), h0, dxilConstResProps(e->m, DXRK_RAWBUF, 0u) };
  DxVal h = dxilCall(e->m, DX_FN_ANNOTATE_HANDLE, ah_args, 3u);
  DxVal q0[4];
  dxBvhLoadU4(e, h, boff, 0u, q0);

  uint32_t tri_bb = dxilAddBlock(e->m);
  uint32_t tri_hit1_bb = dxilAddBlock(e->m);
  uint32_t box_disp_bb = dxilAddBlock(e->m);
  uint32_t box_kind_bb = dxilAddBlock(e->m);
  uint32_t box16_bb = dxilAddBlock(e->m);
  uint32_t box32_bb = dxilAddBlock(e->m);
  uint32_t b32_01_bb = dxilAddBlock(e->m);
  uint32_t b32_mid_bb = dxilAddBlock(e->m);
  uint32_t b32_23_bb = dxilAddBlock(e->m);
  uint32_t b32_end_bb = dxilAddBlock(e->m);
  uint32_t finish_bb = dxilAddBlock(e->m);
  uint32_t fin_sort_bb = dxilAddBlock(e->m);
  uint32_t fin_one_bb = dxilAddBlock(e->m);
  uint32_t fin_single_bb = dxilAddBlock(e->m);
  uint32_t fin_net_bb = dxilAddBlock(e->m);

  dxilCondBr(e->m, is_tri, tri_bb, box_disp_bb);

  // ---- Triangle leaf (ntype 0..3) ----
  dxilSetBlock(e->m, tri_bb);
  DxVal tq1[4], tq2[4], tq3[4];
  dxBvhLoadU4(e, h, boff, 16u, tq1);
  dxBvhLoadU4(e, h, boff, 32u, tq2);
  dxBvhLoadU4(e, h, boff, 48u, tq3);
  DxVal a0[3] = { dxAsF32(e, q0[0]),  dxAsF32(e, q0[1]),  dxAsF32(e, q0[2]) };
  DxVal a1[3] = { dxAsF32(e, q0[3]),  dxAsF32(e, tq1[0]), dxAsF32(e, tq1[1]) };
  DxVal a2[3] = { dxAsF32(e, tq1[2]), dxAsF32(e, tq1[3]), dxAsF32(e, tq2[0]) };
  DxVal a3[3] = { dxAsF32(e, tq2[1]), dxAsF32(e, tq2[2]), dxAsF32(e, tq2[3]) };
  DxVal a4[3] = { dxAsF32(e, tq3[0]), dxAsF32(e, tq3[1]), dxAsF32(e, tq3[2]) };
  DxVal nt0 = dxilCmp(e->m, DX_ICMP_EQ, ntype, c0);
  DxVal nt1 = dxilCmp(e->m, DX_ICMP_EQ, ntype, dxilConstI32(e->m, 1u));
  DxVal le1 = dxilCmp(e->m, DX_ICMP_ULE, ntype, dxilConstI32(e->m, 1u));
  DxVal le2 = dxilCmp(e->m, DX_ICMP_ULE, ntype, dxilConstI32(e->m, 2u));
  DxVal nt2 = dxilCmp(e->m, DX_ICMP_EQ, ntype, dxilConstI32(e->m, 2u));
  DxVal v0[3], v1[3], v2[3], e1[3], e2[3], s[3];
  for (unsigned k = 0; k < 3u; k++) {
    v0[k] = dxilSelect(e->m, DX_TY_FLOAT, nt0, a0[k], dxilSelect(e->m, DX_TY_FLOAT, nt1, a1[k], a2[k]));
    v1[k] = dxilSelect(e->m, DX_TY_FLOAT, nt0, a1[k], dxilSelect(e->m, DX_TY_FLOAT, le2, a3[k], a4[k]));
    v2[k] = dxilSelect(e->m, DX_TY_FLOAT, le1, a2[k], dxilSelect(e->m, DX_TY_FLOAT, nt2, a4[k], a0[k]));
    e1[k] = dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_SUB, v1[k], v0[k], 0u);
    e2[k] = dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_SUB, v2[k], v0[k], 0u);
    s[k]  = dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_SUB, orig[k], v0[k], 0u);
  }
  DxVal p3[3];
  dxBvhCross(e, dir, e2, p3);
  DxVal det = dxBvhDot(e, e1, p3);
  DxVal u_v = dxBvhDot(e, s, p3);
  DxVal det_i = dxFromF32(e, det);
  DxVal sb = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, det_i, dxilConstI32(e->m, 0x80000000u), 0u);
  DxVal ad = dxAsF32(e, dxilBinop(e->m, DX_TY_I32, DX_BIN_XOR, det_i, sb, 0u));
  DxVal su = dxAsF32(e, dxilBinop(e->m, DX_TY_I32, DX_BIN_XOR, dxFromF32(e, u_v), sb, 0u));
  DxVal c1 = dxilBinop(e->m, DX_TY_I1, DX_BIN_AND,
                       dxilBinop(e->m, DX_TY_I1, DX_BIN_AND, dxilCmp(e->m, DX_FCMP_OGT, ad, fz), dxilCmp(e->m, DX_FCMP_OGE, su, fz), 0u),
                       dxilCmp(e->m, DX_FCMP_OLE, su, ad), 0u);
  dxilCondBr(e->m, c1, tri_hit1_bb, done_bb);

  dxilSetBlock(e->m, tri_hit1_bb);
  DxVal qv[3];
  dxBvhCross(e, s, e1, qv);
  DxVal v_v = dxBvhDot(e, dir, qv);
  DxVal t_v = dxBvhDot(e, e2, qv);
  DxVal sv = dxAsF32(e, dxilBinop(e->m, DX_TY_I32, DX_BIN_XOR, dxFromF32(e, v_v), sb, 0u));
  DxVal st = dxAsF32(e, dxilBinop(e->m, DX_TY_I32, DX_BIN_XOR, dxFromF32(e, t_v), sb, 0u));
  DxVal c2 = dxilBinop(e->m, DX_TY_I1, DX_BIN_AND,
                       dxilBinop(e->m, DX_TY_I1, DX_BIN_AND, dxilCmp(e->m, DX_FCMP_OGE, sv, fz),
                                 dxilCmp(e->m, DX_FCMP_OLE, dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_ADD, su, sv, 0u), ad), 0u),
                       dxilBinop(e->m, DX_TY_I1, DX_BIN_AND, dxilCmp(e->m, DX_FCMP_OGE, st, fz),
                                 dxilCmp(e->m, DX_FCMP_OLE, st, dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_MUL, tmax_in, ad, 0u)), 0u), 0u);
  DxVal id_sh = dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, ntype, dxilConstI32(e->m, 3u), 0u);
  DxVal id = dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, tq3[3], id_sh, 0u);
  DxVal b0 = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, id, dxilConstI32(e->m, 3u), 0u);
  DxVal b1 = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, id, dxilConstI32(e->m, 2u), 0u), dxilConstI32(e->m, 3u), 0u);
  DxVal w0 = dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_SUB, dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_SUB, det, u_v, 0u), v_v, 0u);
  DxVal c1_i = dxilConstI32(e->m, 1u), c2_i = dxilConstI32(e->m, 2u);
  DxVal r0 = dxilSelect(e->m, DX_TY_FLOAT, dxilCmp(e->m, DX_ICMP_EQ, b0, c0), w0,
             dxilSelect(e->m, DX_TY_FLOAT, dxilCmp(e->m, DX_ICMP_EQ, b0, c1_i), u_v,
             dxilSelect(e->m, DX_TY_FLOAT, dxilCmp(e->m, DX_ICMP_EQ, b0, c2_i), v_v, fz)));
  DxVal r1 = dxilSelect(e->m, DX_TY_FLOAT, dxilCmp(e->m, DX_ICMP_EQ, b1, c0), w0,
             dxilSelect(e->m, DX_TY_FLOAT, dxilCmp(e->m, DX_ICMP_EQ, b1, c1_i), u_v,
             dxilSelect(e->m, DX_TY_FLOAT, dxilCmp(e->m, DX_ICMP_EQ, b1, c2_i), v_v, fz)));
  DxVal tri_res[4] = {
    dxilSelect(e->m, DX_TY_I32, c2, dxFromF32(e, t_v), tri_miss[0]),
    dxilSelect(e->m, DX_TY_I32, c2, det_i,             tri_miss[1]),
    dxilSelect(e->m, DX_TY_I32, c2, dxFromF32(e, r0),  tri_miss[2]),
    dxilSelect(e->m, DX_TY_I32, c2, dxFromF32(e, r1),  tri_miss[3]),
  };
  dxilBr(e->m, done_bb);

  // ---- Box node (ntype 4 = box16, 5 = box32) ----
  dxilSetBlock(e->m, box_disp_bb);
  DxVal and01 = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, q0[0], q0[1], 0u);
  DxVal and23 = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, q0[2], q0[3], 0u);
  DxVal all_ff = dxilCmp(e->m, DX_ICMP_EQ, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, and01, and23, 0u), ffff);
  dxilCondBr(e->m, all_ff, done_bb, box_kind_bb);

  dxilSetBlock(e->m, box_kind_bb);
  dxilCondBr(e->m, dxilCmp(e->m, DX_ICMP_EQ, ntype, dxilConstI32(e->m, 4u)), box16_bb, box32_bb);

  // box16: 24 fp16 bounds packed in q1, q2, q3
  dxilSetBlock(e->m, box16_bb);
  DxVal b16_q[12];
  dxBvhLoadU4(e, h, boff, 16u, &b16_q[0]);
  dxBvhLoadU4(e, h, boff, 32u, &b16_q[4]);
  dxBvhLoadU4(e, h, boff, 48u, &b16_q[8]);
  DxVal bf[24];
  for (unsigned k = 0; k < 12u; k++) {
    bf[2u * k + 0u] = dxF16ToF32(e, b16_q[k]);
    bf[2u * k + 1u] = dxF16ToF32(e, dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, b16_q[k], dxilConstI32(e->m, 16u), 0u));
  }
  DxVal b16_out[4], b16_td[4], b16_m = c0;
  for (unsigned c = 0; c < 4u; c++) {
    DxVal hit = c0;
    dxBvhTestBox(e, q0[c], &bf[c * 6u], &bf[c * 6u + 3u], orig, inv_dir, tmax_in, ffff, finf, &b16_out[c], &b16_td[c], &hit);
    b16_m = dxilBinop(e->m, DX_TY_I32, DX_BIN_OR, b16_m, dxilSelect(e->m, DX_TY_I32, hit, dxilConstI32(e->m, 1u << c), c0), 0u);
  }
  dxilBr(e->m, finish_bb);

  // box32: two lazy halves (boxes 0..1 from q1..q3, boxes 2..3 from q4..q6)
  dxilSetBlock(e->m, box32_bb);
  dxilCondBr(e->m, dxilCmp(e->m, DX_ICMP_NE, and01, ffff), b32_01_bb, b32_mid_bb);

  dxilSetBlock(e->m, b32_01_bb);
  DxVal b32_a[12];
  dxBvhLoadU4(e, h, boff, 16u, &b32_a[0]);
  dxBvhLoadU4(e, h, boff, 32u, &b32_a[4]);
  dxBvhLoadU4(e, h, boff, 48u, &b32_a[8]);
  DxVal f32_a[12];
  for (unsigned k = 0; k < 12u; k++) f32_a[k] = dxAsF32(e, b32_a[k]);
  DxVal b32_o0, b32_t0, b32_h0, b32_o1, b32_t1, b32_h1;
  dxBvhTestBox(e, q0[0], &f32_a[0], &f32_a[3], orig, inv_dir, tmax_in, ffff, finf, &b32_o0, &b32_t0, &b32_h0);
  dxBvhTestBox(e, q0[1], &f32_a[6], &f32_a[9], orig, inv_dir, tmax_in, ffff, finf, &b32_o1, &b32_t1, &b32_h1);
  DxVal b32_m01 = dxilBinop(e->m, DX_TY_I32, DX_BIN_OR,
                            dxilSelect(e->m, DX_TY_I32, b32_h0, dxilConstI32(e->m, 1u), c0),
                            dxilSelect(e->m, DX_TY_I32, b32_h1, dxilConstI32(e->m, 2u), c0), 0u);
  dxilBr(e->m, b32_mid_bb);

  dxilSetBlock(e->m, b32_mid_bb);
  DxVal p32_o0 = dxilPhi(e->m, DX_TY_I32); dxilPhiAdd(e->m, p32_o0, ffff, box32_bb); dxilPhiAdd(e->m, p32_o0, b32_o0, b32_01_bb);
  DxVal p32_o1 = dxilPhi(e->m, DX_TY_I32); dxilPhiAdd(e->m, p32_o1, ffff, box32_bb); dxilPhiAdd(e->m, p32_o1, b32_o1, b32_01_bb);
  DxVal p32_t0 = dxilPhi(e->m, DX_TY_FLOAT); dxilPhiAdd(e->m, p32_t0, finf, box32_bb); dxilPhiAdd(e->m, p32_t0, b32_t0, b32_01_bb);
  DxVal p32_t1 = dxilPhi(e->m, DX_TY_FLOAT); dxilPhiAdd(e->m, p32_t1, finf, box32_bb); dxilPhiAdd(e->m, p32_t1, b32_t1, b32_01_bb);
  DxVal p32_m01 = dxilPhi(e->m, DX_TY_I32); dxilPhiAdd(e->m, p32_m01, c0, box32_bb); dxilPhiAdd(e->m, p32_m01, b32_m01, b32_01_bb);
  dxilCondBr(e->m, dxilCmp(e->m, DX_ICMP_NE, and23, ffff), b32_23_bb, b32_end_bb);

  dxilSetBlock(e->m, b32_23_bb);
  DxVal b32_b[12];
  dxBvhLoadU4(e, h, boff, 64u, &b32_b[0]);
  dxBvhLoadU4(e, h, boff, 80u, &b32_b[4]);
  dxBvhLoadU4(e, h, boff, 96u, &b32_b[8]);
  DxVal f32_b[12];
  for (unsigned k = 0; k < 12u; k++) f32_b[k] = dxAsF32(e, b32_b[k]);
  DxVal b32_o2, b32_t2, b32_h2, b32_o3, b32_t3, b32_h3;
  dxBvhTestBox(e, q0[2], &f32_b[0], &f32_b[3], orig, inv_dir, tmax_in, ffff, finf, &b32_o2, &b32_t2, &b32_h2);
  dxBvhTestBox(e, q0[3], &f32_b[6], &f32_b[9], orig, inv_dir, tmax_in, ffff, finf, &b32_o3, &b32_t3, &b32_h3);
  DxVal b32_m23 = dxilBinop(e->m, DX_TY_I32, DX_BIN_OR,
                            dxilSelect(e->m, DX_TY_I32, b32_h2, dxilConstI32(e->m, 4u), c0),
                            dxilSelect(e->m, DX_TY_I32, b32_h3, dxilConstI32(e->m, 8u), c0), 0u);
  dxilBr(e->m, b32_end_bb);

  dxilSetBlock(e->m, b32_end_bb);
  DxVal p32_o2 = dxilPhi(e->m, DX_TY_I32); dxilPhiAdd(e->m, p32_o2, ffff, b32_mid_bb); dxilPhiAdd(e->m, p32_o2, b32_o2, b32_23_bb);
  DxVal p32_o3 = dxilPhi(e->m, DX_TY_I32); dxilPhiAdd(e->m, p32_o3, ffff, b32_mid_bb); dxilPhiAdd(e->m, p32_o3, b32_o3, b32_23_bb);
  DxVal p32_t2 = dxilPhi(e->m, DX_TY_FLOAT); dxilPhiAdd(e->m, p32_t2, finf, b32_mid_bb); dxilPhiAdd(e->m, p32_t2, b32_t2, b32_23_bb);
  DxVal p32_t3 = dxilPhi(e->m, DX_TY_FLOAT); dxilPhiAdd(e->m, p32_t3, finf, b32_mid_bb); dxilPhiAdd(e->m, p32_t3, b32_t3, b32_23_bb);
  DxVal p32_m23 = dxilPhi(e->m, DX_TY_I32); dxilPhiAdd(e->m, p32_m23, c0, b32_mid_bb); dxilPhiAdd(e->m, p32_m23, b32_m23, b32_23_bb);
  DxVal b32_out[4] = { p32_o0, p32_o1, p32_o2, p32_o3 };
  DxVal b32_td[4]  = { p32_t0, p32_t1, p32_t2, p32_t3 };
  DxVal b32_m = dxilBinop(e->m, DX_TY_I32, DX_BIN_OR, p32_m01, p32_m23, 0u);
  dxilBr(e->m, finish_bb);

  // ---- g_bvh_finish: mask==0, !sort, single-hit, or 5-CAS sort network ----
  dxilSetBlock(e->m, finish_bb);
  DxVal fch[4], ftd[4];
  for (unsigned c = 0; c < 4u; c++) {
    fch[c] = dxilPhi(e->m, DX_TY_I32);   dxilPhiAdd(e->m, fch[c], b16_out[c], box16_bb); dxilPhiAdd(e->m, fch[c], b32_out[c], b32_end_bb);
    ftd[c] = dxilPhi(e->m, DX_TY_FLOAT); dxilPhiAdd(e->m, ftd[c], b16_td[c],  box16_bb); dxilPhiAdd(e->m, ftd[c], b32_td[c],  b32_end_bb);
  }
  DxVal fmask = dxilPhi(e->m, DX_TY_I32); dxilPhiAdd(e->m, fmask, b16_m, box16_bb); dxilPhiAdd(e->m, fmask, b32_m, b32_end_bb);
  dxilCondBr(e->m, dxilCmp(e->m, DX_ICMP_EQ, fmask, c0), done_bb, fin_sort_bb);

  dxilSetBlock(e->m, fin_sort_bb);
  dxilCondBr(e->m, sort_f, fin_one_bb, done_bb);

  dxilSetBlock(e->m, fin_one_bb);
  DxVal mm1 = dxilBinop(e->m, DX_TY_I32, DX_BIN_SUB, fmask, dxilConstI32(e->m, 1u), 0u);
  DxVal is_single = dxilCmp(e->m, DX_ICMP_EQ, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, fmask, mm1, 0u), c0);
  dxilCondBr(e->m, is_single, fin_single_bb, fin_net_bb);

  dxilSetBlock(e->m, fin_single_bb);
  DxVal m1 = dxilCmp(e->m, DX_ICMP_NE, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, fmask, dxilConstI32(e->m, 1u), 0u), c0);
  DxVal m2 = dxilCmp(e->m, DX_ICMP_NE, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, fmask, dxilConstI32(e->m, 2u), 0u), c0);
  DxVal m4 = dxilCmp(e->m, DX_ICMP_NE, dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, fmask, dxilConstI32(e->m, 4u), 0u), c0);
  DxVal sh0 = dxilSelect(e->m, DX_TY_I32, m1, fch[0], dxilSelect(e->m, DX_TY_I32, m2, fch[1], dxilSelect(e->m, DX_TY_I32, m4, fch[2], fch[3])));
  dxilBr(e->m, done_bb);

  dxilSetBlock(e->m, fin_net_bb);
  DxVal sch[4] = { fch[0], fch[1], fch[2], fch[3] };
  DxVal std[4] = { ftd[0], ftd[1], ftd[2], ftd[3] };
  static const uint8_t kSw[5][2] = { {0,1}, {2,3}, {0,2}, {1,3}, {1,2} };
  for (unsigned si = 0; si < 5u; si++) {
    unsigned A = kSw[si][0], B = kSw[si][1];
    DxVal sw = dxilCmp(e->m, DX_FCMP_OGT, std[A], std[B]);
    DxVal fa = dxilSelect(e->m, DX_TY_FLOAT, sw, std[B], std[A]);
    DxVal fb = dxilSelect(e->m, DX_TY_FLOAT, sw, std[A], std[B]);
    DxVal ca = dxilSelect(e->m, DX_TY_I32,   sw, sch[B], sch[A]);
    DxVal cb = dxilSelect(e->m, DX_TY_I32,   sw, sch[A], sch[B]);
    std[A] = fa; std[B] = fb; sch[A] = ca; sch[B] = cb;
  }
  dxilBr(e->m, done_bb);

  // ---- Final merge & dmask unpack ----
  dxilSetBlock(e->m, done_bb);
  e->blk_exit[v2_bb] = done_bb;
  DxVal fin_res[4];
  for (unsigned k = 0; k < 4u; k++) {
    DxVal phi = dxilPhi(e->m, DX_TY_I32);
    if (!exec_always) dxilPhiAdd(e->m, phi, c0, pre_bb);
    dxilPhiAdd(e->m, phi, inv_res[k], invalid_bb);
    dxilPhiAdd(e->m, phi, tri_miss[k], tri_bb);
    dxilPhiAdd(e->m, phi, tri_res[k], tri_hit1_bb);
    dxilPhiAdd(e->m, phi, ffff, box_disp_bb);
    dxilPhiAdd(e->m, phi, ffff, finish_bb);
    dxilPhiAdd(e->m, phi, fch[k], fin_sort_bb);
    dxilPhiAdd(e->m, phi, k == 0u ? sh0 : ffff, fin_single_bb);
    dxilPhiAdd(e->m, phi, sch[k], fin_net_bb);
    fin_res[k] = phi;
  }
  DxVal out_parts[4];
  unsigned out_k = 0u;
  for (unsigned ch = 0; ch < 4u; ch++) {
    if ((dmask >> ch) & 1u) out_parts[out_k++] = fin_res[ch];
  }
  dxSetMultiRes(e, in->dst, out_parts, (uint8_t)out_k);
}

static void dxEmitParam(DxEmit *e, const V2Inst *in) {
  const gpuProgram *p = e->fn->c->p;
  unsigned reg = in->reg;
  int is_v = (reg >= 256u);
  unsigned rnum = is_v ? (reg - 256u) : reg;
  for (uint32_t k = 0; k < p->ninit; k++) {
    const gpuInit *gi = &p->init[k];
    if ((gi->vgpr != 0) != is_v) continue;
    if (rnum < gi->reg || rnum >= gi->reg + gi->count) continue;
    unsigned x = gi->index + (rnum - gi->reg);
    if (!is_v && gi->kind == GPU_IN_USER) {
      e->vmap[in->dst] = dxHasGroupList(e) && (x == XN_GROUP_LIST_EM || x == XN_GROUP_LIST_REC) ? dxGroupListWord(e, x == XN_GROUP_LIST_EM ? 1u : 2u) : dxGetUserWord(e, x);
      return;
    }
    if (gi->kind == GPU_IN_CONST) {
      e->vmap[in->dst] = dxilConstI32(e->m, gi->index);
      return;
    }
    if (p->stage == GPU_VERTEX) {
      e->vmap[in->dst] = gi->kind == GPU_IN_VERTEX_ID ? e->vs_id[0] :
                         gi->kind == GPU_IN_INSTANCE_ID ? e->vs_id[1] : dxilConstI32(e->m, 0);
      return;
    }
    if (p->stage == GPU_MESH) {
      DxilMod *m = e->m;
      DxVal v = dxilConstI32(m, 0);
      if (gi->kind == GPU_IN_MERGED_WAVE) {
        DxVal wave = dxilBinop(m, DX_TY_I32, DX_BIN_LSHR, dxGetFlatTid(e), dxilConstI32(m, 6), 0);
        v = dxilBinop(m, DX_TY_I32, DX_BIN_SHL, wave, dxilConstI32(m, 24), 0);
      } else if (gi->kind == GPU_IN_VERTEX_ID) {
        if (!x) { dxFail(e, "mesh vertex stride"); return; }
        v = dxilBinop(m, DX_TY_I32, DX_BIN_MUL, e->ms_number, dxilConstI32(m, x), 0);
      }
      e->vmap[in->dst] = v;
      return;
    }
    if (e->is_pixel) {
      if (gi->kind == GPU_IN_POS) {
        if (e->ps_pos_sig == UINT32_MAX) { dxFail(e, "PS missing SV_Position sig"); return; }
        DxVal la[5] = { dxilConstI32(e->m, DXOP_LOAD_INPUT), dxilConstI32(e->m, e->ps_pos_sig),
                        dxilConstI32(e->m, 0u), dxilConstI8(e->m, (uint8_t)(x & 3u)), dxilConstUndef(e->m, DX_TY_I32) };
        e->vmap[in->dst] = dxFromF32(e, dxilCall(e->m, DX_FN_LOAD_INPUT_F32, la, 5u));
        return;
      }
      if (gi->kind == GPU_IN_POS_FIXED) {
        if (e->ps_pos_sig == UINT32_MAX) { dxFail(e, "PS missing SV_Position sig"); return; }
        DxVal lx[5] = { dxilConstI32(e->m, DXOP_LOAD_INPUT), dxilConstI32(e->m, e->ps_pos_sig),
                        dxilConstI32(e->m, 0u), dxilConstI8(e->m, 0u), dxilConstUndef(e->m, DX_TY_I32) };
        DxVal ly[5] = { dxilConstI32(e->m, DXOP_LOAD_INPUT), dxilConstI32(e->m, e->ps_pos_sig),
                        dxilConstI32(e->m, 0u), dxilConstI8(e->m, 1u), dxilConstUndef(e->m, DX_TY_I32) };
        DxVal ux = dxilCast(e->m, DX_TY_I32, DX_CAST_FPTOUI, dxilCall(e->m, DX_FN_LOAD_INPUT_F32, lx, 5u));
        DxVal uy = dxilCast(e->m, DX_TY_I32, DX_CAST_FPTOUI, dxilCall(e->m, DX_FN_LOAD_INPUT_F32, ly, 5u));
        e->vmap[in->dst] = dxilBinop(e->m, DX_TY_I32, DX_BIN_OR, ux,
                                     dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, uy, dxilConstI32(e->m, 16u), 0u), 0u);
        return;
      }
      if (gi->kind == GPU_IN_FRONT) {
        if (e->ps_front_sig == UINT32_MAX) { dxFail(e, "PS missing SV_IsFrontFace sig"); return; }
        DxVal la[5] = { dxilConstI32(e->m, DXOP_LOAD_INPUT), dxilConstI32(e->m, e->ps_front_sig),
                        dxilConstI32(e->m, 0u), dxilConstI8(e->m, 0u), dxilConstUndef(e->m, DX_TY_I32) };
        DxVal ff = dxilCmp(e->m, DX_ICMP_NE, dxilCall(e->m, DX_FN_LOAD_INPUT_I32, la, 5u), dxilConstI32(e->m, 0u));
        e->vmap[in->dst] = dxilSelect(e->m, DX_TY_I32, ff, dxilConstI32(e->m, ~0u), dxilConstI32(e->m, 0u));
        return;
      }
      if (gi->kind == GPU_IN_COVERAGE) {
        DxVal ca[1] = { dxilConstI32(e->m, DXOP_COVERAGE) };
        e->vmap[in->dst] = dxilCall(e->m, DX_FN_COVERAGE, ca, 1u);
        if (p->flags & GPU_F_STIPPLE)
          e->vmap[in->dst] = dxilSelect(e->m, DX_TY_I32, e->ps_covered, e->vmap[in->dst], dxilConstI32(e->m, 0));
        return;
      }
      if (gi->kind == GPU_IN_BARY) {
        unsigned mode = gi->index;
        unsigned part = rnum - gi->reg;
        if (mode == 3u && part == 2u) {
          if (e->ps_pos_sig == UINT32_MAX) { dxFail(e, "PS PULL bary missing SV_Position"); return; }
          DxVal la[5] = { dxilConstI32(e->m, DXOP_LOAD_INPUT), dxilConstI32(e->m, e->ps_pos_sig),
                          dxilConstI32(e->m, 0u), dxilConstI8(e->m, 3u), dxilConstUndef(e->m, DX_TY_I32) };
          // DXIL SV_Position.w is 1/pos_.w (clip.w); RDNA2 PULL part 2 is Metal pos_.w (1/clip.w).
          DxVal wv = dxilCall(e->m, DX_FN_LOAD_INPUT_F32, la, 5u);
          DxVal inv_w = dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_SDIV /* fdiv */, dxilConstF32(e->m, 1.0f), wv, e->fp_fmf);
          e->vmap[in->dst] = dxFromF32(e, inv_w);
          return;
        }
        if (e->ps_bary_sig == UINT32_MAX || part >= 2u) { dxFail(e, "PS missing SV_Barycentrics sig"); return; }
        DxVal ba[5] = { dxilConstI32(e->m, DXOP_LOAD_INPUT), dxilConstI32(e->m, e->ps_bary_sig),
                        dxilConstI32(e->m, 0u), dxilConstI8(e->m, (uint8_t)(1u + part)), dxilConstUndef(e->m, DX_TY_I32) };
        DxVal bv = dxilCall(e->m, DX_FN_LOAD_INPUT_F32, ba, 5u);
        if (mode == 3u) {
          if (e->ps_pos_sig == UINT32_MAX) { dxFail(e, "PS PULL bary missing SV_Position"); return; }
          DxVal wa[5] = { dxilConstI32(e->m, DXOP_LOAD_INPUT), dxilConstI32(e->m, e->ps_pos_sig),
                          dxilConstI32(e->m, 0u), dxilConstI8(e->m, 3u), dxilConstUndef(e->m, DX_TY_I32) };
          DxVal wv = dxilCall(e->m, DX_FN_LOAD_INPUT_F32, wa, 5u);
          bv = dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_SDIV /* fdiv */, bv, wv, e->fp_fmf);
        }
        e->vmap[in->dst] = dxFromF32(e, bv);
        return;
      }
      if (gi->kind == GPU_IN_PRIM_MASK) {
        e->vmap[in->dst] = dxilConstI32(e->m, 0u);
        return;
      }
    }
    if (gi->kind == GPU_IN_GROUP_ID) {
      e->vmap[in->dst] = dxHasGroupList(e) && x % 3u == 0u ? dxGroupListWord(e, 0u) : dxGetGroupId(e, x % 3u);
      return;
    }
    if (gi->kind == GPU_IN_GROUP_INFO) {
      unsigned g0 = p->group[0] ? p->group[0] : 1u, g1 = p->group[1] ? p->group[1] : 1u, g2 = p->group[2] ? p->group[2] : 1u;
      unsigned prod = g0 * g1 * g2;
      unsigned wsize = e->fn->wave64 ? 64u : 32u;
      unsigned nwaves = (prod + wsize - 1u) / wsize;
      if (nwaves <= 1u) {
        e->vmap[in->dst] = dxilConstI32(e->m, nwaves | 0x80000000u);
        return;
      }
      uint32_t saved_bb = dxilCurBlock(e->m);
      dxilSetBlock(e->m, e->prologue_bb);
      if (e->flat_tid == DX_VAL_NONE) {
        DxVal fa[1] = { dxilConstI32(e->m, DXOP_FLAT_TID_IN_GROUP) };
        e->flat_tid = dxilCall(e->m, DX_FN_FLAT_TID_IN_GROUP, fa, 1u);
      }
      DxVal first_w = dxilCmp(e->m, DX_ICMP_ULT, e->flat_tid, dxilConstI32(e->m, wsize));
      e->vmap[in->dst] = dxilSelect(e->m, DX_TY_I32, first_w,
                                    dxilConstI32(e->m, nwaves | 0x80000000u),
                                    dxilConstI32(e->m, nwaves));
      dxilSetBlock(e->m, saved_bb);
      return;
    }
    if (gi->kind == GPU_IN_LOCAL_ID) {
      e->vmap[in->dst] = dxGetTidInGroup(e, x % 3u);
      return;
    }
    if (gi->kind == GPU_IN_LOCAL_ID_PACKED) {
      uint32_t saved_bb = dxilCurBlock(e->m);
      dxilSetBlock(e->m, e->prologue_bb);
      DxVal lx = dxGetTidInGroup(e, 0u);
      DxVal ly = dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, dxGetTidInGroup(e, 1u), dxilConstI32(e->m, 10u), 0u);
      DxVal lz = dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, dxGetTidInGroup(e, 2u), dxilConstI32(e->m, 20u), 0u);
      e->vmap[in->dst] = dxilBinop(e->m, DX_TY_I32, DX_BIN_OR, dxilBinop(e->m, DX_TY_I32, DX_BIN_OR, lx, ly, 0u), lz, 0u);
      dxilSetBlock(e->m, saved_bb);
      return;
    }
  }
  e->vmap[in->dst] = dxilConstI32(e->m, 0u);
}

static inline int dxPsIsUintTgt(const C *c, unsigned k) {
  return c->p->export_format[k] == 7u || ((c->uintTargets >> k) & 1u) != 0u;
}
static inline int dxPsIsSintTgt(const C *c, unsigned k) {
  return c->p->export_format[k] == 8u || ((c->sintTargets >> k) & 1u) != 0u;
}

// Is every depth this pixel program exports op(x, its own interpolated depth)? op v_min_f32: never larger; without an export the depth stays 0, which is never larger either.
// op v_max_f32: never smaller (the leaves in the sun's shadow maps); there a path without an export gets the pixel's own depth from the last maximum in the store at the end.
static int dxDepthOneWay(const V2Func *fn, const char *op) {
  const gpuProgram *p = fn->c->p;
  int n = 0;
  for (uint32_t i = 0; i < fn->ninst; i++) {
    const V2Inst *in = &fn->insts[i];
    if ((in->flags & V2_F_DEAD) || in->kind != V2_OP_EXPORT || (in->aux0 & 0x3fu) != 8u || !((in->aux0 >> 8) & 1u)) continue;
    V2Val v = in->nargs ? fn->args[in->arg_off] : V2_VAL_NONE;
    for (int hop = 0; hop < 8 && v < fn->nval && fn->def_inst[v] < fn->ninst; hop++) {   // through plain copies
      const V2Inst *d = &fn->insts[fn->def_inst[v]];
      if ((d->kind != V2_OP_COPY && d->kind != V2_OP_BITCAST) || !d->nargs) break;
      v = fn->args[d->arg_off];
    }
    if (v >= fn->nval || fn->def_inst[v] >= fn->ninst) return 0;
    const V2Inst *m = &fn->insts[fn->def_inst[v]];
    if (m->kind != V2_OP_VALU || m->aux0 >= (uint32_t)V2_NVECTOR_ROWS || strcmp(v2VectorRows[m->aux0].name, op) ||
        (m->flags & (V2_F_CLAMP | V2_F_OMOD_MASK))) return 0;
    int own = 0;
    for (uint32_t a = 0; a < 2u && a < m->nargs; a++) {
      V2Val q = fn->args[m->arg_off + a];
      if (v2ModNeg(m->aux1, a) || v2ModAbs(m->aux1, a) || v2ModSext(m->aux1, a) || v2ModSel(m->aux1, a) != 6) continue;
      if (q >= fn->nval || fn->def_inst[q] >= fn->ninst) continue;
      const V2Inst *d = &fn->insts[fn->def_inst[q]];
      if (d->kind != V2_OP_PARAM || d->reg < 256u) continue;
      for (uint32_t k = 0; k < p->ninit; k++) {
        const gpuInit *gi = &p->init[k];
        if (gi->vgpr && gi->kind == GPU_IN_POS && d->reg - 256u >= gi->reg && d->reg - 256u < gi->reg + gi->count && gi->index + (d->reg - 256u - gi->reg) == 2u) own = 1;
      }
    }
    if (!own) return 0;
    n++;
  }
  return n > 0;
}

static void dxSetupPixelSigs(DxEmit *e, const uint8_t *skip_inst, gpuReflect *reflect_out) {
  const V2Func *fn = e->fn;
  const C *c = fn->c;
  const gpuProgram *p = c->p;

  // Map pixel.c HOW[] mode (0..7) -> DXIL InterpolationMode
  static const uint8_t kDxInterp[8] = {
    6u, /* PERSP_SAMPLE */   2u, /* PERSP_CENTER */   3u, /* PERSP_CENTROID */ 2u, /* PULL */
    7u, /* LINEAR_SAMPLE */  4u, /* LINEAR_CENTER */  5u, /* LINEAR_CENTROID */ 1u, /* FLAT */
  };

  int use_pos = 0, use_front = 0, use_bary = 0;
  uint8_t bary_interp = 0;
  uint32_t pos_mask = 0u, bary_mask = 0u;
  if (p->flags & GPU_F_STIPPLE) { use_pos = 1; pos_mask = 3; e->ps_has_kills = 1; }
  int stores_mem = 0, stores_img = 0;
  for (uint32_t i = 0; i < fn->ninst; i++) {
    if (skip_inst[i]) continue;
    const V2Inst *in = &fn->insts[i];
    if (in->kind == V2_OP_KILL) e->ps_has_kills = 1;
    if ((dxLean() & LEAN_PLANE) && in->kind == V2_OP_INTERP && in->nargs && !(in->aux1 & 192u) && in->aux0 < 32u) {
      uint8_t want = (fn->attr_modes[in->aux0] & 112u) ? 4u : 2u;   // the barycentrics of the attribute's own mode
      if (use_bary && bary_interp != want) { dxFail(e, "mixed persp/linear barycentrics require MSL"); return; }
      use_bary = 1; bary_interp = want; bary_mask |= 6u;
    }
    if (in->kind == V2_OP_BD_STORE || in->kind == V2_OP_BUF_STORE || in->kind == V2_OP_BUF_ATOMIC ||
        in->kind == V2_OP_GLOBAL_STORE || in->kind == V2_OP_GLOBAL_ATOMIC) stores_mem = 1;
    if (in->kind == V2_OP_IMG_OP) {
      const char *inm = c->op[in->aux0].i.row->name;
      if (strncmp(inm, "image_store", 11) == 0 || strncmp(inm, "image_atomic", 12) == 0) stores_img = 1;
    }
    if (in->kind == V2_OP_PARAM && in->reg >= 256u) {
      unsigned rnum = in->reg - 256u;
      for (uint32_t k = 0; k < p->ninit; k++) {
        const gpuInit *gi = &p->init[k];
        if (!gi->vgpr || rnum < gi->reg || rnum >= gi->reg + gi->count) continue;
        unsigned x = gi->index + (rnum - gi->reg);
        if (gi->kind == GPU_IN_POS) { use_pos = 1; pos_mask |= 1u << (x & 3u); }
        else if (gi->kind == GPU_IN_POS_FIXED) { use_pos = 1; pos_mask |= 3u; }
        else if (gi->kind == GPU_IN_FRONT) { use_front = 1; }
        else if (gi->kind == GPU_IN_BARY) {
          unsigned mode = gi->index;
          unsigned part = rnum - gi->reg;
          if (mode >= 7u) { dxFail(e, "unsupported bary mode %u", mode); return; }
          uint8_t want_interp = (mode < 4u) ? 2u : 4u;
          if (use_bary && bary_interp != want_interp) { dxFail(e, "mixed persp/linear barycentrics require MSL"); return; }
          if (mode == 3u || want_interp == 2u) { use_pos = 1; pos_mask |= 8u; }
          if (part < 2u) {
            use_bary = 1;
            bary_interp = want_interp;
            bary_mask |= 1u << (1u + part);
          }
        }
      }
    }
  }

  uint8_t sem_w[32] = {0};
  uint32_t attr_read_a = 0u, attr_read_l = 0u, attr_read_h = 0u;
  uint64_t attr_width_a = 0ull;
  for (unsigned a = 0; a < 32u; a++) {
    for (int m = 0; m < 8; m++) {
      if ((fn->attr_modes[a] >> m) & 1u) {
        unsigned s = p->attr[a].semantic;
        uint8_t w = !c->compactAttrs ? 3u : (fn->attr_chan[a] & 8u) ? 3u : (fn->attr_chan[a] & 4u) ? 2u : 1u;
        if (s < 32u && w > sem_w[s]) sem_w[s] = w;
      }
    }
  }
  for (unsigned s = 0; s < 32u; s++) if (sem_w[s]) attr_width_a |= (uint64_t)sem_w[s] << (2u * s);
  for (unsigned a = 0; a < 32u; a++) {
    for (int h = 0; h < 3; h++) {
      for (int m = 0; m < 8; m++) {
        if ((fn->attr_modes[a] >> (8 * h + m)) & 1u) {
          unsigned s = p->attr[a].semantic;
          if (s < 32u) {
            if (h == 0) attr_read_a |= 1u << s;
            else if (h == 1) attr_read_l |= 1u << s;
            else attr_read_h |= 1u << s;
          } else if (c->compactAttrs) {
            dxFail(e, "PS compact semantic %u >= 32", s);
            return;
          }
        }
      }
    }
  }

  uint32_t split_mask = 0u;
  if (c->compactAttrs) {
    unsigned base_n = (unsigned)__builtin_popcount(attr_read_a) +
                      (unsigned)__builtin_popcount(attr_read_l) +
                      (unsigned)__builtin_popcount(attr_read_h);
    unsigned room = base_n < 31u ? 31u - base_n : 0u;
    for (unsigned s = 0; s < 32u && room; s++) if (sem_w[s] == 2u) { split_mask |= 1u << s; room--; }
  }

  int32_t next_row = 0;
  if (use_pos) {
    e->ps_pos_sig = dxilAddInputSig(e->m, "SV_Position", 0u, 9u, 3u, 4u, 4u, next_row++, 0, pos_mask ? pos_mask : 15u);
  }
  for (unsigned a = 0; a < 32u; a++) {
    for (int h = 0; h < 3; h++) {
      int mode = -1;
      for (int m = 0; m < 8; m++) if ((fn->attr_modes[a] >> (8 * h + m)) & 1u) { mode = m; break; }
      if (mode < 0) continue;
      unsigned s = p->attr[a].semantic;
      uint8_t interp = kDxInterp[mode & 7];
      if (h == 0) {
        uint8_t w = !c->compactAttrs ? 3u : (s < 32u ? sem_w[s] : 3u);
        if (c->compactAttrs && w == 2u && s < 32u && ((split_mask >> s) & 1u)) {
          int32_t ar = next_row++;
          e->ps_attr_sig[a][0] = dxilAddInputSig(e->m, "A", s, 9u, 0u, interp, 2u, ar, 0, 3u);
          e->ps_attr_z_sig[a]  = dxilAddInputSig(e->m, "Z", s, 9u, 0u, interp, 1u, ar, 2, 1u);
        } else {
          uint8_t cols = (w == 1u) ? 2u : (w == 2u) ? 3u : 4u;
          e->ps_attr_sig[a][0] = dxilAddInputSig(e->m, "A", s, 9u, 0u, interp, cols, next_row++, 0, (1u << cols) - 1u);
        }
      } else {
        uint8_t cty = c->compactAttrs ? 8u : 9u;
        if (cty == 8u) {
          e->ps_attr_is_f16[a][h] = 1u;
          dxilAddSfi0(e->m, DX_SFI_NATIVE_16BIT);
        }
        e->ps_attr_sig[a][h] = dxilAddInputSig(e->m, h == 1 ? "L" : "H", s, cty, 0u, interp, 4u, next_row++, 0, 15u);
      }
    }
  }
  if (use_front) {
    e->ps_front_sig = dxilAddInputSig(e->m, "SV_IsFrontFace", 0u, 5u, 13u, 1u, 1u, next_row++, 0, 1u);
  }
  if (use_bary) {
    e->ps_bary_interp = bary_interp;
    e->ps_bary_sig = dxilAddInputSig(e->m, "SV_Barycentrics", 0u, 9u, 28u, bary_interp, 3u, -1, -1, bary_mask ? bary_mask : 6u);
    dxilAddSfi0(e->m, DX_SFI_BARYCENTRICS);
  }
  if (next_row > 32) { dxFail(e, "PS input rows %d > 32", next_row); return; }

  for (unsigned k = 0; k < 8u; k++) {
    if (!((fn->exported_mask >> k) & 1u)) continue;
    int is_u = dxPsIsUintTgt(c, k);
    int is_s = dxPsIsSintTgt(c, k);
    uint8_t cty = is_u ? 5u : is_s ? 4u : 9u;
    e->ps_rt_sig[k] = dxilAddOutputSig(e->m, "SV_Target", k, cty, 16u, 4u, (int32_t)k, 0, 15u);
    if (is_u || is_s) {
      e->ps_rt_is_int[k] = 1u;
      e->ps_int_rt_mask |= (uint8_t)(1u << k);
    }
  }
  if (fn->depth_out) {
    e->ps_depth_less = (dxLean() & LEAN_DEPTH) && e->ps_pos_sig != UINT32_MAX && (pos_mask & 4u) && dxDepthOneWay(fn, "v_min_f32");
    e->ps_depth_more = !e->ps_depth_less && !fn->exported_mask /* shadow maps only: the water 55f764c3 has colours and keeps its text */ && (dxLean() & LEAN_DEPTH) && e->ps_pos_sig != UINT32_MAX && (pos_mask & 4u) && dxDepthOneWay(fn, "v_max_f32");
    e->ps_depth_sig = e->ps_depth_less ? dxilAddOutputSig(e->m, "SV_DepthLessEqual", 0u, 9u, 18u, 1u, -1, -1, 1u)
                     : e->ps_depth_more ? dxilAddOutputSig(e->m, "SV_DepthGreaterEqual", 0u, 9u, 19u, 1u, -1, -1, 1u)
                                       : dxilAddOutputSig(e->m, "SV_Depth", 0u, 9u, 17u, 1u, -1, -1, 1u);
  }
  if (fn->coverage_out) {
    e->ps_cov_sig = dxilAddOutputSig(e->m, "SV_Coverage", 0u, 5u, 14u, 1u, -1, -1, 1u);
  }
  if (fn->stencil_out) {
    e->ps_stencil_sig = dxilAddOutputSig(e->m, "SV_StencilRef", 0u, 5u, 20u, 1u, -1, -1, 1u);
    dxilSetPsFlags(e->m, 1ull << 11);
  }

  if (reflect_out) {
    reflect_out->attr_read_a = attr_read_a;
    reflect_out->attr_read_l = attr_read_l;
    reflect_out->attr_read_h = attr_read_h;
    reflect_out->attr_width_a = attr_width_a;
    reflect_out->targets_written = fn->exported_mask;
    reflect_out->writes_depth = fn->depth_out;
    reflect_out->writes_stencil = fn->stencil_out;
    reflect_out->writes_coverage = fn->coverage_out;
    reflect_out->kills = e->ps_has_kills ? 1u : 0u;
    reflect_out->stores_memory = stores_mem ? 1u : 0u;
    reflect_out->stores_image = stores_img ? 1u : 0u;
  }
}

// The corner values P0, P10, P20 of an attribute's channel, so that A = P0 + i * P10 + j * P20 in each pixel of the quad.
// Same arithmetic as pixelBaryBase / pixelBaryPlane of the text route, once per channel, before any guest control flow.
static const DxVal *dxPsPlane(DxEmit *e, unsigned attr, unsigned chan) {
  DxVal *pl = e->ps_plane[attr][chan], *b = e->ps_pl_base;
  if (pl[0] != DX_VAL_NONE) return pl;
  uint32_t sig = (chan == 2u && e->ps_attr_z_sig[attr] != UINT32_MAX) ? e->ps_attr_z_sig[attr] : e->ps_attr_sig[attr][0];
  uint8_t  col = (chan == 2u && e->ps_attr_z_sig[attr] != UINT32_MAX) ? 0u : (uint8_t)chan;
  if (sig == UINT32_MAX || e->ps_bary_sig == UINT32_MAX) { dxFail(e, "PS INTERP missing sig a%u", attr); return NULL; }
  uint32_t saved_bb = dxilCurBlock(e->m);
  dxilSetBlock(e->m, e->prologue_bb);
  #define PLF(op, x, y) dxilBinop(e->m, DX_TY_FLOAT, op, x, y, e->fp_fmf)
  if (b[0] == DX_VAL_NONE) {
    for (unsigned k = 0; k < 2u; k++) {
      DxVal la[5] = { dxilConstI32(e->m, DXOP_LOAD_INPUT), dxilConstI32(e->m, e->ps_bary_sig),
                      dxilConstI32(e->m, 0u), dxilConstI8(e->m, (uint8_t)(1u + k)), dxilConstUndef(e->m, DX_TY_I32) };
      b[k] = dxilCall(e->m, DX_FN_LOAD_INPUT_F32, la, 5u);
      b[2u + k] = dxCallUnaryF32(e, DXOP_DERIV_COARSEX, b[k]);
      b[4u + k] = dxCallUnaryF32(e, DXOP_DERIV_COARSEY, b[k]);
    }
    DxVal det = dxCallTerF32(e, DXOP_FMA, b[2], b[5], PLF(DX_BIN_MUL, dxNegF32(e, b[3]), b[4]));
    DxVal big = dxilCmp(e->m, DX_FCMP_OGT, dxCallUnaryF32(e, DXOP_FABS, det), dxilConstF32(e->m, 1e-20f));
    b[6] = dxilSelect(e->m, DX_TY_FLOAT, big, PLF(DX_BIN_SDIV, dxilConstF32(e->m, 1.0f), det), dxilConstF32(e->m, 0.0f));
  }
  DxVal la[5] = { dxilConstI32(e->m, DXOP_LOAD_INPUT), dxilConstI32(e->m, sig),
                  dxilConstI32(e->m, 0u), dxilConstI8(e->m, col), dxilConstUndef(e->m, DX_TY_I32) };
  DxVal A = dxilCall(e->m, DX_FN_LOAD_INPUT_F32, la, 5u);
  DxVal X = dxCallUnaryF32(e, DXOP_DERIV_COARSEX, A), Y = dxCallUnaryF32(e, DXOP_DERIV_COARSEY, A);
  DxVal u = PLF(DX_BIN_MUL, dxCallTerF32(e, DXOP_FMA, X, b[5], PLF(DX_BIN_MUL, dxNegF32(e, Y), b[3])), b[6]);
  DxVal v = PLF(DX_BIN_MUL, dxCallTerF32(e, DXOP_FMA, b[2], Y, PLF(DX_BIN_MUL, dxNegF32(e, b[4]), X)), b[6]);
  pl[0] = dxCallTerF32(e, DXOP_FMA, dxNegF32(e, b[1]), v, dxCallTerF32(e, DXOP_FMA, dxNegF32(e, b[0]), u, A));
  pl[1] = u; pl[2] = v;
  #undef PLF
  dxilSetBlock(e->m, saved_bb);
  return pl;
}

static void dxEmitPsInterp(DxEmit *e, const V2Inst *in) {
  unsigned attr = in->aux0, chan = in->aux1 & 3u, half = (in->aux1 >> 6) & 3u;
  unsigned hi_dst = (in->aux1 >> 8) & 1u, rtz = (in->aux1 >> 9) & 1u;
  if (in->aux1 & V2_INTERP_P1_TOKEN) { dxFail(e, "interp_f16 p1 token"); return; }   // build2 removes every token
  if (attr >= 32u || half >= 3u) { dxFail(e, "PS INTERP bad attr=%u half=%u", attr, half); return; }
  if (half == 0u && in->nargs != 0u) {
    if (!(dxLean() & LEAN_PLANE)) { dxFail(e, "non-native bary interp requires MSL"); return; }
    const DxVal *pl = dxPsPlane(e, attr, chan);
    if (!pl) return;
    const V2Val *av = e->fn->args + in->arg_off;   // P1: i * P10 + P0; P2: j * P20 + what P1 left
    DxVal r = in->nargs == 1u ? dxCallTerF32(e, DXOP_FMA, dxAsF32(e, dxGetVal(e, av[0])), pl[1], pl[0])
                              : dxCallTerF32(e, DXOP_FMA, dxAsF32(e, dxGetVal(e, av[0])), pl[2], dxAsF32(e, dxGetVal(e, av[1])));
    e->vmap[in->dst] = dxFromF32(e, r);
    return;
  }
  if (half == 0u) {
    uint32_t sig = (chan == 2u && e->ps_attr_z_sig[attr] != UINT32_MAX) ? e->ps_attr_z_sig[attr] : e->ps_attr_sig[attr][0];
    uint8_t col  = (chan == 2u && e->ps_attr_z_sig[attr] != UINT32_MAX) ? 0u : (uint8_t)chan;
    if (sig == UINT32_MAX) { dxFail(e, "PS INTERP missing sig a%u", attr); return; }
    DxVal la[5] = { dxilConstI32(e->m, DXOP_LOAD_INPUT), dxilConstI32(e->m, sig),
                    dxilConstI32(e->m, 0u), dxilConstI8(e->m, col), dxilConstUndef(e->m, DX_TY_I32) };
    e->vmap[in->dst] = dxFromF32(e, dxilCall(e->m, DX_FN_LOAD_INPUT_F32, la, 5u));
  } else {
    uint32_t sig = e->ps_attr_sig[attr][half];
    if (sig == UINT32_MAX) { dxFail(e, "PS INTERP missing half sig a%u h=%u", attr, half); return; }
    DxVal h32;
    if (e->ps_attr_is_f16[attr][half]) {
      DxVal la[5] = { dxilConstI32(e->m, DXOP_LOAD_INPUT), dxilConstI32(e->m, sig),
                      dxilConstI32(e->m, 0u), dxilConstI8(e->m, (uint8_t)chan), dxilConstUndef(e->m, DX_TY_I32) };
      DxVal hf = dxilCall(e->m, DX_FN_LOAD_INPUT_F16, la, 5u);
      DxVal h16 = dxilCast(e->m, DX_TY_I16, DX_CAST_BITCAST, hf);
      h32 = dxilCast(e->m, DX_TY_I32, DX_CAST_ZEXT, h16);
    } else {
      DxVal la[5] = { dxilConstI32(e->m, DXOP_LOAD_INPUT), dxilConstI32(e->m, sig),
                      dxilConstI32(e->m, 0u), dxilConstI8(e->m, (uint8_t)chan), dxilConstUndef(e->m, DX_TY_I32) };
      DxVal fv = dxilCall(e->m, DX_FN_LOAD_INPUT_F32, la, 5u);
      if (rtz && e->native_f16 && (dxLean() & LEAN_RTZ)) {
        // Nearest (fptrunc), then one step down in magnitude where that went away from zero: the next half below |x| with the same
        // sign, 0x7bff above 65504. A compare with NaN is false; infinity equals itself. The converter's own f32tof16 rounds
        // toward zero by itself, with a clamp, a mask and a select, and wrong for halves below 2^-14: the fix below repairs those.
        DxVal h = dxilCast(e->m, DX_TY_HALF, DX_CAST_FPTRUNC, fv);
        DxVal up = dxilCmp(e->m, DX_FCMP_OGT, dxCallUnaryF32(e, DXOP_FABS, dxilCast(e->m, DX_TY_FLOAT, DX_CAST_FPEXT, h)),
                           dxCallUnaryF32(e, DXOP_FABS, fv));
        DxVal hi = dxHalfToI32(e, h);
        h32 = dxilSelect(e->m, DX_TY_I32, up, dxilBinop(e->m, DX_TY_I32, DX_BIN_SUB, hi, dxilConstI32(e->m, 1u), 0u), hi);
        goto rounded;
      }
      DxVal fa[2] = { dxilConstI32(e->m, DXOP_F32_TO_F16), fv };
      h32 = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxilCall(e->m, DX_FN_F32_TO_F16, fa, 2u), dxilConstI32(e->m, 0xffffu), 0u);
      if (rtz) {
        // MODE f16 round toward zero (aux1 bit 9; MSL: g_rtz). f32tof16 rounds to nearest even: where that result is
        // larger in magnitude than the f32, step its magnitude down by one (the f16 below |x|, sign kept; above
        // 65504 this gives 0x7bff, as g_rtz). Not for NaN (f32 magnitude > 0x7f800000) nor where it is exact.
        DxVal fb = dxilCast(e->m, DX_TY_I32, DX_CAST_BITCAST, fv);
        DxVal fm = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, fb, dxilConstI32(e->m, 0x7fffffffu), 0u);
        DxVal ba[2] = { dxilConstI32(e->m, DXOP_F16_TO_F32), h32 };
        DxVal bm = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, dxilCast(e->m, DX_TY_I32, DX_CAST_BITCAST, dxilCall(e->m, DX_FN_F16_TO_F32, ba, 2u)),
                             dxilConstI32(e->m, 0x7fffffffu), 0u);
        DxVal up = dxilBinop(e->m, DX_TY_I1, DX_BIN_AND, dxilCmp(e->m, DX_ICMP_ULE, fm, dxilConstI32(e->m, 0x7f800000u)),
                             dxilCmp(e->m, DX_ICMP_UGT, bm, fm), 0u);
        h32 = dxilSelect(e->m, DX_TY_I32, up, dxilBinop(e->m, DX_TY_I32, DX_BIN_SUB, h32, dxilConstI32(e->m, 1u), 0u), h32);
      }
    }
  rounded:;
    DxVal prev = dxGetVal(e, e->fn->args[in->arg_off]);
    if (hi_dst) {
      e->vmap[in->dst] = dxilBinop(e->m, DX_TY_I32, DX_BIN_OR,
                                   dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, prev, dxilConstI32(e->m, 0xffffu), 0u),
                                   dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, h32, dxilConstI32(e->m, 16u), 0u), 0u);
    } else {
      e->vmap[in->dst] = dxilBinop(e->m, DX_TY_I32, DX_BIN_OR,
                                   dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, prev, dxilConstI32(e->m, 0xffff0000u), 0u),
                                   h32, 0u);
    }
  }
}

static void dxEmitPsExport(DxEmit *e, const V2Inst *in, uint32_t v2_bb) {
  unsigned tgt = in->aux0 & 0x3fu, en = (in->aux0 >> 8) & 0xfu, compr = (in->aux0 >> 12) & 1u;
  const V2Val *av = e->fn->args + in->arg_off;
  if (in->nargs < 5u) { dxFail(e, "PS EXPORT bad nargs"); return; }
  DxVal vals[4] = { dxGetVal(e, av[0]), dxGetVal(e, av[1]), dxGetVal(e, av[2]), dxGetVal(e, av[3]) };
  int exec_always = dxExecAlways(e, av[4], v2_bb);
  uint32_t cont_bb = dxilCurBlock(e->m);
  if (!exec_always) {
    uint32_t do_bb = dxilAddBlock(e->m);
    cont_bb = dxilAddBlock(e->m);
    dxilCondBr(e->m, dxGetVal(e, av[4]), do_bb, cont_bb);
    dxilSetBlock(e->m, do_bb);
  }
  if (tgt < 8u && e->ps_rt_sig[tgt] != UINT32_MAX) {
    unsigned f = e->fn->c->p->export_format[tgt];
    for (unsigned k = 0; k < 4u; k++) {
      int on = compr ? (((en >> (k & ~1u)) & 1u) != 0u) : (((en >> k) & 1u) != 0u);
      if (!on) continue;
      DxVal x = vals[compr ? (k >> 1) : k];
      if (compr) {
        x = (k & 1u) ? dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, x, dxilConstI32(e->m, 16u), 0u)
                     : dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, x, dxilConstI32(e->m, 0xffffu), 0u);
      }
      DxVal out_u32 = x;
      if (f == 4u) {
        if (e->native_f16) out_u32 = dxFromF32(e, dxF16ToF32(e, x));
        else {
          DxVal fa[2] = { dxilConstI32(e->m, DXOP_F16_TO_F32), x };
          out_u32 = dxFromF32(e, dxilCall(e->m, DX_FN_F16_TO_F32, fa, 2u));
        }
      } else if (f == 5u) {
        DxVal fv = dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_MUL, dxilCast(e->m, DX_TY_FLOAT, DX_CAST_UITOFP, x),
                             dxilConstF32(e->m, 1.0f / 65535.0f), e->fp_fmf);
        out_u32 = dxFromF32(e, fv);
      } else if (f == 6u) {
        DxVal sx = dxilBinop(e->m, DX_TY_I32, DX_BIN_ASHR, dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, x, dxilConstI32(e->m, 16u), 0u),
                             dxilConstI32(e->m, 16u), 0u);
        DxVal fv = dxilBinop(e->m, DX_TY_FLOAT, DX_BIN_MUL, dxilCast(e->m, DX_TY_FLOAT, DX_CAST_SITOFP, sx),
                             dxilConstF32(e->m, 1.0f / 32767.0f), e->fp_fmf);
        out_u32 = dxFromF32(e, dxCallBinF32(e, DXOP_FMAX, fv, dxilConstF32(e->m, -1.0f)));
      } else if (f == 8u) {
        out_u32 = dxilBinop(e->m, DX_TY_I32, DX_BIN_ASHR, dxilBinop(e->m, DX_TY_I32, DX_BIN_SHL, x, dxilConstI32(e->m, 16u), 0u),
                            dxilConstI32(e->m, 16u), 0u);
      }
      dxilStoreI32(e->m, e->ps_rt_slot[tgt][k], out_u32);
    }
  } else if (tgt == 8u) {
    if ((en & 1u) && e->ps_depth_sig != UINT32_MAX)   dxilStoreI32(e->m, e->ps_depth_slot, vals[0]);
    if ((en & 2u) && e->ps_stencil_sig != UINT32_MAX) {
      DxVal st = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND,
                           dxilBinop(e->m, DX_TY_I32, DX_BIN_LSHR, vals[1], dxilConstI32(e->m, 16u), 0u),
                           dxilConstI32(e->m, 255u), 0u);
      dxilStoreI32(e->m, e->ps_stencil_slot, st);
    }
    if ((en & 4u) && e->ps_cov_sig != UINT32_MAX) dxilStoreI32(e->m, e->ps_cov_slot, vals[2]);
  }
  if (!exec_always) {
    dxilBr(e->m, cont_bb);
    dxilSetBlock(e->m, cont_bb);
    e->blk_exit[v2_bb] = cont_bb;
  }
}

static void dxEmitPsEpilogue(DxEmit *e) {
  if (e->ps_has_kills && e->ps_valid_slot != DX_VAL_NONE) {
    DxVal vld = dxilLoadI32(e->m, e->ps_valid_slot);
    DxVal dead = dxilCmp(e->m, DX_ICMP_EQ, vld, dxilConstI32(e->m, 0u));
    if (e->fn->c->p->flags & GPU_F_STIPPLE)
      dead = dxilSelect(e->m, DX_TY_I1, e->ps_covered, dead, dxilConstI1(e->m, true));
    DxVal da[2] = { dxilConstI32(e->m, DXOP_DISCARD), dead };
    dxilCall(e->m, DX_FN_DISCARD, da, 2u);
  }
  for (unsigned k = 0; k < 8u; k++) {
    if (e->ps_rt_sig[k] == UINT32_MAX) continue;
    DxVal rgba[4];
    for (unsigned ch = 0; ch < 4; ch++) {
      DxVal v = dxilLoadI32(e->m, e->ps_rt_slot[k][ch]);
      rgba[ch] = e->ps_rt_is_int[k] ? v : dxAsF32(e, v);
    }
    for (unsigned ch = 0; ch < 4; ch++) {
      DxVal sa[5] = { dxilConstI32(e->m, DXOP_STORE_OUTPUT), dxilConstI32(e->m, e->ps_rt_sig[k]),
                      dxilConstI32(e->m, 0u), dxilConstI8(e->m, (uint8_t)ch), rgba[ch] };
      dxilCall(e->m, e->ps_rt_is_int[k] ? DX_FN_STORE_OUTPUT_I32 : DX_FN_STORE_OUTPUT_F32, sa, 5u);
    }
  }
  if (e->ps_depth_sig != UINT32_MAX) {
    DxVal depth = dxAsF32(e, dxilLoadI32(e->m, e->ps_depth_slot));
    if (e->ps_depth_less || e->ps_depth_more) {   // once more the exact minimum (maximum): the promise must hold for a number that is none, too
      DxVal la[5] = { dxilConstI32(e->m, DXOP_LOAD_INPUT), dxilConstI32(e->m, e->ps_pos_sig),
                      dxilConstI32(e->m, 0u), dxilConstI8(e->m, 2u), dxilConstUndef(e->m, DX_TY_I32) };
      depth = dxCallBinF32(e, e->ps_depth_less ? DXOP_FMIN : DXOP_FMAX, depth, dxilCall(e->m, DX_FN_LOAD_INPUT_F32, la, 5u));
    }
    DxVal sa[5] = { dxilConstI32(e->m, DXOP_STORE_OUTPUT), dxilConstI32(e->m, e->ps_depth_sig),
                    dxilConstI32(e->m, 0u), dxilConstI8(e->m, 0u), depth };
    dxilCall(e->m, DX_FN_STORE_OUTPUT_F32, sa, 5u);
  }
  if (e->ps_cov_sig != UINT32_MAX) {
    DxVal sa[5] = { dxilConstI32(e->m, DXOP_STORE_OUTPUT), dxilConstI32(e->m, e->ps_cov_sig),
                    dxilConstI32(e->m, 0u), dxilConstI8(e->m, 0u), dxilLoadI32(e->m, e->ps_cov_slot) };
    dxilCall(e->m, DX_FN_STORE_OUTPUT_I32, sa, 5u);
  }
  if (e->ps_stencil_sig != UINT32_MAX) {
    DxVal sa[5] = { dxilConstI32(e->m, DXOP_STORE_OUTPUT), dxilConstI32(e->m, e->ps_stencil_sig),
                    dxilConstI32(e->m, 0u), dxilConstI8(e->m, 0u), dxilLoadI32(e->m, e->ps_stencil_slot) };
    dxilCall(e->m, DX_FN_STORE_OUTPUT_I32, sa, 5u);
  }
  dxilRetVoid(e->m);
}

static int dxClassifyOpName(const char *nm) {
  if (!nm) return 0; // 0=neutral, 1=F32, 2=U32, 3=I32
  // Float conversions FROM int: consume int! (handle in use-side separately)
  if (strstr(nm, "_f32") || strstr(nm, "_f16")) {
    if (strstr(nm, "cvt_f32_u") || strstr(nm, "cvt_f32_ubyte")) return 1; // produces f32
    if (strstr(nm, "cvt_f32_i")) return 1; // produces f32
    if (strstr(nm, "cvt_u32_f") || strstr(nm, "cvt_u16_f") || strstr(nm, "cvt_pk") || strstr(nm, "pack_b32_f16")) return 2; // produces u32
    if (strstr(nm, "cvt_i32_f") || strstr(nm, "cvt_i16_f")) return 3; // produces i32
    return 1;
  }
  if (strstr(nm, "_i32") || strstr(nm, "_i16") || strstr(nm, "_i24")) return 3;
  if (strstr(nm, "_u32") || strstr(nm, "_u16") || strstr(nm, "_u24") ||
      strstr(nm, "_b32") || strstr(nm, "_b16") || strstr(nm, "_b64")) {
    if (!strcmp(nm, "v_mov_b32") || !strcmp(nm, "s_mov_b32") ||
        !strcmp(nm, "v_cndmask_b32") || !strcmp(nm, "s_cselect_b32") ||
        !strcmp(nm, "v_readfirstlane_b32") || !strcmp(nm, "v_readlane_b32"))
      return 0;
    return 2;
  }
  return 0;
}

static int dxClassifyConsumer(const V2Func *fn, const V2Inst *u, uint32_t arg_idx) {
  if (u->kind == V2_OP_MUL_LEGACY || u->kind == V2_OP_MAD_LEGACY) return 1;
  if (u->kind == V2_OP_BUF_LOAD || u->kind == V2_OP_BUF_STORE || u->kind == V2_OP_BD_LOAD || u->kind == V2_OP_BD_STORE)
    return 2; // buffer index/offset is u32
  if (u->kind == V2_OP_IMG_OP) {
    const char *nm = (u->aux0 < fn->c->nop) ? fn->c->op[u->aux0].i.row->name : "";
    if (!strcmp(nm, "image_load") || !strcmp(nm, "image_load_mip") || !strcmp(nm, "image_store")) {
      unsigned naddr = u->aux1 & 0xffu;
      if (arg_idx >= 1u && arg_idx < 1u + naddr) return 2; // integer texel coords
      return 0;
    }
    return 1; // sample/gather float coords
  }
  if (u->kind == V2_OP_CMP) {
    const char *nm = (u->src_op < fn->c->nop) ? fn->c->op[u->src_op].i.row->name : "";
    if (strstr(nm, "_f32") || strstr(nm, "_f16")) return 1;
    if (strstr(nm, "_i32") || strstr(nm, "_i16")) return 3;
    if (strstr(nm, "_u32") || strstr(nm, "_u16")) return 2;
    return 0;
  }
  const char *nm = (u->src_op < fn->c->nop) ? fn->c->op[u->src_op].i.row->name : NULL;
  if (!nm) return 0;
  if (strstr(nm, "cvt_f32_u") || strstr(nm, "cvt_f32_ubyte") || strstr(nm, "cvt_f16_u")) return 2;
  if (strstr(nm, "cvt_f32_i") || strstr(nm, "cvt_f16_i")) return 3;
  if (strstr(nm, "cvt_u32_f") || strstr(nm, "cvt_i32_f") || strstr(nm, "cvt_f16_f32") || strstr(nm, "cvt_pkrtz_f16_f32")) return 1;
  return dxClassifyOpName(nm);
}

static void dxVoteDef(const V2Func *fn, V2Val v, int depth, uint32_t votes[4]) {
  if (depth > 5 || v >= fn->nval || fn->def_inst[v] >= fn->ninst) return;
  const V2Inst *d = &fn->insts[fn->def_inst[v]];
  if (d->kind == V2_OP_CONST) {
    uint32_t c = (uint32_t)d->imm64;
    if (c == 0u) return; // neutral (both 0.0f and 0u)
    uint32_t exp = (c >> 23) & 0xffu;
    if (exp >= 0x30u && exp <= 0x5fu) votes[1]++; // looks like normal float constant (e.g. 1.0f = 0x3f800000)
    return;
  }
  if (d->kind == V2_OP_COPY || d->kind == V2_OP_BITCAST) {
    if (d->nargs >= 1u) dxVoteDef(fn, fn->args[d->arg_off], depth + 1, votes);
    return;
  }
  if (d->kind == V2_OP_PSEL || d->kind == V2_OP_SELECT) {
    if (d->nargs >= 3u) {
      dxVoteDef(fn, fn->args[d->arg_off + 1u], depth + 1, votes);
      dxVoteDef(fn, fn->args[d->arg_off + 2u], depth + 1, votes);
    }
    return;
  }
  if (d->kind == V2_OP_PHI) {
    for (uint32_t a = 0; a < d->nargs && a < 8u; a++)
      dxVoteDef(fn, fn->args[d->arg_off + a], depth + 1, votes);
    return;
  }
  if (d->kind == V2_OP_MUL_LEGACY || d->kind == V2_OP_MAD_LEGACY) { votes[1] += 2u; return; }
  if (d->kind == V2_OP_IMG_OP) {
    const char *nm = (d->aux0 < fn->c->nop) ? fn->c->op[d->aux0].i.row->name : "";
    if (!strncmp(nm, "image_sample", 12) || !strncmp(nm, "image_gather", 12)) { votes[1] += 2u; return; }
  }
  const char *nm = (d->src_op < fn->c->nop) ? fn->c->op[d->src_op].i.row->name : NULL;
  int cls = dxClassifyOpName(nm);
  if (cls > 0) votes[cls] += 2u;
  else if (d->kind == V2_OP_VALU && d->nargs == 1u && nm && !strcmp(nm, "v_mov_b32"))
    dxVoteDef(fn, fn->args[d->arg_off], depth + 1, votes);
}

static void dxVoteUses(const V2Func *fn, V2Val v, int depth, uint32_t votes[4]) {
  if (depth > 6 || v >= fn->nval) return;
  for (uint32_t j = 0; j < fn->ninst; j++) {
    const V2Inst *u = &fn->insts[j];
    if (u->flags & V2_F_DEAD) continue;
    for (uint32_t a = 0; a < u->nargs; a++) {
      if (fn->args[u->arg_off + a] != v) continue;
      if (u->kind == V2_OP_RESULT_PART || u->kind == V2_OP_COPY || u->kind == V2_OP_BITCAST ||
          u->kind == V2_OP_PSEL || u->kind == V2_OP_SELECT || u->kind == V2_OP_PHI ||
          u->kind == V2_OP_READFIRSTLANE || u->kind == V2_OP_READLANE) {
        if (u->dst < fn->nval) dxVoteUses(fn, u->dst, depth + 1, votes);
      } else {
        int cls = dxClassifyConsumer(fn, u, a);
        if (cls > 0) votes[cls] += 2u;
      }
      break;
    }
  }
}

static uint8_t dxPickClsFromVotes(const uint32_t v[4]) {
  if (v[2] > v[1] && v[2] >= v[3]) return 1u; // U32
  if (v[3] > v[1] && v[3] > v[2])  return 2u; // I32
  return 0u; // F32 default
}

// A texture of whole numbers that the shader also samples as floats cannot have one kind: its fact is dropped, so that the other facts of the shader
// still count (until 29 Dec 2026 the whole form was refused, dxEmitImgOp "integer view used in floating sample").
static void dxDropSampledInts(DxEmit *e, const uint8_t *skip_inst, VariantProof *vp) {
  const V2Func *fn = e->fn;
  for (uint32_t i = 0; i < fn->ninst; i++) {
    const V2Inst *in = &fn->insts[i];
    if (skip_inst[i] || in->kind != V2_OP_IMG_OP) continue;
    const char *nm = fn->c->op[in->aux0].i.row->name;
    const V2Val v = fn->args[in->arg_off];
    if (v >= fn->nval || !(!strncmp(nm, "image_sample", 12) || !strcmp(nm, "image_get_lod") || (!strncmp(nm, "image_gather4", 13) && strstr(nm, "_c")))) continue;
    const uint32_t s = e->v_bp_slot[v];
    if (s < VARIANT_MAX_SLOTS && (vproofBit(vp->uint_view_mask, s) || vproofBit(vp->sint_view_mask, s))) {
      vp->uint_view_mask[s >> 6] &= ~(1ull << (s & 63u));
      vp->sint_view_mask[s >> 6] &= ~(1ull << (s & 63u));
      vproofSetBit(e->open_view, s);
    } else if (s == 0xfffeu) {
      for (uint32_t k = 0; k < vp->n_tb_specs && k < VARIANT_MAX_TB; k++) {
        VariantTbSpec *t = &vp->tb_specs[k];
        if (t->bp_slot == V2_RAW_VIEW && t->user_word == e->v_raw_uw[v] && t->first_byte == e->v_raw_off[v] && t->mode > 1u) t->mode = 0xffu;
      }
    }
  }
}

// 1: all uses that say anything say the same, 2: they do not, 0: none says anything.
static uint8_t dxVotesAgree(const uint32_t v[4]) { const int n = (v[1] != 0u) + (v[2] != 0u) + (v[3] != 0u); return n == 1 ? 1u : n ? 2u : 0u; }

// Facts nobody recorded: a texture's kind as the shader's code uses its values (V2_GUESS_KINDS), after dxInferAllSlotTypes has counted the uses. A recorded fact stays.
static void dxGuessKinds(DxEmit *e, const uint8_t *skip_inst, VariantProof *vp) {
  const V2Func *fn = e->fn;
  for (uint32_t s = 0; s < e->bp->nslots && s < VARIANT_MAX_SLOTS; s++) {
    if (e->slot_agree[s] != 1u || vproofBit(vp->float_view_mask, s) || vproofBit(vp->uint_view_mask, s) || vproofBit(vp->sint_view_mask, s)) continue;
    vproofSetBit(e->slot_comp_cls[s] == 1u ? vp->uint_view_mask : e->slot_comp_cls[s] == 2u ? vp->sint_view_mask : vp->float_view_mask, s);
  }
  uint32_t own = vp->n_tb_specs;   // the recorded ones
  for (uint32_t i = 0; i < fn->ninst; i++) {
    if (skip_inst[i] || fn->insts[i].kind != V2_OP_IMG_OP || !e->inst_agree[i]) continue;
    const V2Val v = fn->args[fn->insts[i].arg_off];
    if (v >= fn->nval || e->v_bp_slot[v] != 0xfffeu) continue;
    int known = 0;
    for (uint32_t k = 0; k < own && k < VARIANT_MAX_TB; k++)
      known |= vp->tb_specs[k].bp_slot == V2_RAW_VIEW && vp->tb_specs[k].user_word == e->v_raw_uw[v] && vp->tb_specs[k].first_byte == e->v_raw_off[v];
    if (!known) vproofMergeTb(vp, V2_RAW_VIEW, e->v_raw_uw[v], e->v_raw_off[v], e->inst_agree[i] == 1u ? (uint8_t)(e->inst_comp_cls[i] + 1u) : 0xffu);   // two uses that disagree leave it open
  }
}

static void dxInferAllSlotTypes(DxEmit *e, const uint8_t *skip_inst, const VariantProof *vp) {
  const V2Func *fn = e->fn;
  const BindPlan *bp = e->bp;
  uint32_t (*sv)[4] = (uint32_t (*)[4])calloc(bp->nslots ? bp->nslots : 1u, sizeof(*sv));
  if (!sv) return;
  for (uint32_t i = 0; i < fn->ninst; i++) {
    if (skip_inst[i]) continue;
    const V2Inst *in = &fn->insts[i];
    if (in->kind == V2_OP_BUF_LOAD && in->dst < fn->nval) {
      const char *nm = fn->c->op[in->aux0].i.row->name;
      if (strstr(nm, "format")) {
        uint32_t v[4] = {0,0,0,0};
        dxVoteUses(fn, in->dst, 0, v);
        e->inst_comp_cls[i] = dxPickClsFromVotes(v);
        uint32_t s = e->inst_bp_slot[i];
        if (s < bp->nslots) for (int k = 1; k < 4; k++) sv[s][k] += v[k];
      }
    } else if (in->kind == V2_OP_IMG_OP) {
      const char *nm = fn->c->op[in->aux0].i.row->name;
      V2Val view_v = fn->args[in->arg_off];
      if (view_v >= fn->nval) continue;
      uint32_t v_bp = e->v_bp_slot[view_v];
      uint32_t v[4] = {0,0,0,0};
      if (!strcmp(nm, "image_store")) {
        unsigned naddr = in->aux1 & 0xffu;
        unsigned dmask = instField(&fn->c->op[in->aux0].i, 8, 4);
        uint32_t ab = in->arg_off + 1u;
        unsigned di = 0u;
        for (unsigned ch = 0; ch < 4u; ch++) {
          if (((dmask >> ch) & 1u) && ab + naddr + di < in->arg_off + in->nargs - 1u)
            dxVoteDef(fn, fn->args[ab + naddr + di++], 0, v);
        }
      } else if (!strcmp(nm, "image_load") || !strcmp(nm, "image_load_mip")) {
        if (in->dst < fn->nval) dxVoteUses(fn, in->dst, 0, v);
      } else if (!strncmp(nm, "image_sample", 12)) {
        v[1] += 100u; // sampled textures are float
      } else if (!strncmp(nm, "image_gather", 12)) {
        if (strstr(nm, "_c")) v[1] += 100u;
        else if (in->dst < fn->nval) dxVoteUses(fn, in->dst, 0, v);
      }
      if (v_bp < bp->nslots) {
        for (int k = 1; k < 4; k++) sv[v_bp][k] += v[k];
      } else if (v_bp == 0xfffeu) {
        e->inst_comp_cls[i] = dxPickClsFromVotes(v);
        e->inst_agree[i] = dxVotesAgree(v);
      } else if (v_bp == 0xfffffffeu && e->v_phi_inst[view_v] < fn->ninst) {
        const V2Inst *ph = &fn->insts[e->v_phi_inst[view_v]];
        for (uint32_t a = 0; a < ph->nargs; a++) {
          uint32_t sk = dxFindBpSlotForSmem(e, fn->args[ph->arg_off + a], BIND_OP_VIEW);
          if (sk < bp->nslots) for (int k = 1; k < 4; k++) sv[sk][k] += v[k];
        }
      }
    }
  }
  for (uint32_t s = 0; s < bp->nslots; s++) {
    e->slot_comp_cls[s] = dxPickClsFromVotes(sv[s]);
    e->slot_agree[s] = dxVotesAgree(sv[s]);
    if (vp && s < VARIANT_MAX_SLOTS) {
      if (vproofBit(vp->uint_view_mask, s)) e->slot_comp_cls[s] = 1u;
      else if (vproofBit(vp->sint_view_mask, s)) e->slot_comp_cls[s] = 2u;
      else if (vproofBit(vp->float_view_mask, s)) e->slot_comp_cls[s] = 0u;
    }
  }
  // Harmonize arms of any view PHI so every arm shares the combined vote
  for (uint32_t i = 0; i < fn->ninst; i++) {
    if (skip_inst[i]) continue;
    const V2Inst *in = &fn->insts[i];
    if (in->kind != V2_OP_IMG_OP) continue;
    V2Val view_v = fn->args[in->arg_off];
    if (view_v < fn->nval && e->v_bp_slot[view_v] == 0xfffffffeu && e->v_phi_inst[view_v] < fn->ninst) {
      const V2Inst *ph = &fn->insts[e->v_phi_inst[view_v]];
      uint32_t comb[4] = {0,0,0,0};
      uint8_t vp_cls = 255u;
      for (uint32_t a = 0; a < ph->nargs; a++) {
        uint32_t sk = dxFindBpSlotForSmem(e, fn->args[ph->arg_off + a], BIND_OP_VIEW);
        if (sk < bp->nslots) {
          for (int k = 1; k < 4; k++) comb[k] += sv[sk][k];
          if (vp && sk < VARIANT_MAX_SLOTS && vp_cls == 255u) {
            if (vproofBit(vp->uint_view_mask, sk)) vp_cls = 1u;
            else if (vproofBit(vp->sint_view_mask, sk)) vp_cls = 2u;
            else if (vproofBit(vp->float_view_mask, sk)) vp_cls = 0u;
          }
        }
      }
      uint8_t cls = (vp_cls != 255u) ? vp_cls : dxPickClsFromVotes(comb);
      for (uint32_t a = 0; a < ph->nargs; a++) {
        uint32_t sk = dxFindBpSlotForSmem(e, fn->args[ph->arg_off + a], BIND_OP_VIEW);
        if (sk < bp->nslots) e->slot_comp_cls[sk] = cls;
      }
    }
  }
  // Propagate shared uw/off votes across raw (0xfffe) BUF_LOAD and IMG_OP instructions
  for (uint32_t i = 0; i < fn->ninst; i++) {
    if (skip_inst[i]) continue;
    if (fn->insts[i].kind == V2_OP_BUF_LOAD && e->inst_bp_slot[i] == 0xfffeu) {
      uint16_t uw = e->inst_raw_uw[i]; uint32_t off = e->inst_raw_off[i];
      if (uw == 0xffffu) {
        for (uint32_t u = 0; u < bp->nuses; u++) {
          if (bp->uses[u].effect_id == i && (bp->uses[u].flags & BIND_F_STATIC)) {
            uw = bp->uses[u].user_word; off = bp->uses[u].first_byte; break;
          }
        }
      }
      if (uw == 0xffffu || e->inst_comp_cls[i] != 0u) continue;
      for (uint32_t j = 0; j < fn->ninst; j++) {
        if (skip_inst[j] || fn->insts[j].kind != V2_OP_BUF_LOAD || e->inst_bp_slot[j] != 0xfffeu || e->inst_comp_cls[j] == 0u) continue;
        uint16_t uw2 = e->inst_raw_uw[j]; uint32_t off2 = e->inst_raw_off[j];
        if (uw2 == 0xffffu) {
          for (uint32_t u = 0; u < bp->nuses; u++) {
            if (bp->uses[u].effect_id == j && (bp->uses[u].flags & BIND_F_STATIC)) { uw2 = bp->uses[u].user_word; off2 = bp->uses[u].first_byte; break; }
          }
        }
        if (uw2 == uw && off2 == off) { e->inst_comp_cls[i] = e->inst_comp_cls[j]; break; }
      }
    } else if (fn->insts[i].kind == V2_OP_IMG_OP) {
      V2Val vv = fn->args[fn->insts[i].arg_off];
      if (vv >= fn->nval || e->v_bp_slot[vv] != 0xfffeu || e->inst_comp_cls[i] != 0u) continue;
      uint16_t uw = e->v_raw_uw[vv]; uint32_t off = e->v_raw_off[vv];
      for (uint32_t j = 0; j < fn->ninst; j++) {
        if (skip_inst[j] || fn->insts[j].kind != V2_OP_IMG_OP || e->inst_comp_cls[j] == 0u) continue;
        V2Val vv2 = fn->args[fn->insts[j].arg_off];
        if (vv2 < fn->nval && e->v_bp_slot[vv2] == 0xfffeu && e->v_raw_uw[vv2] == uw && e->v_raw_off[vv2] == off) {
          e->inst_comp_cls[i] = e->inst_comp_cls[j];
          break;
        }
      }
    }
  }
  for (uint32_t i = 0; vp && vp->specialize == VARIANT_MSC_SLOT_CLASSES && i < fn->ninst; i++) {
    if (skip_inst[i] || fn->insts[i].kind != V2_OP_IMG_OP) continue;
    const V2Val v = fn->args[fn->insts[i].arg_off];
    const int rk = v < fn->nval && e->v_bp_slot[v] == 0xfffeu ? dxRawViewFact(e, e->v_raw_uw[v], e->v_raw_off[v]) : -1;
    if (rk >= 0) e->inst_comp_cls[i] = (uint8_t)rk;
  }
  free(sv);
}

// A full 64-thread group executes one guest wave. Stage one word per
// physical lane (no racing writers), then rendezvous before reading the
// other half and again before scratch is reused, including on backedges.
static void dxTgSync(DxilMod *m) {
  DxVal args[] = {dxilConstI32(m, DXOP_BARRIER), dxilConstI32(m, 9u)};
  dxilCall(m, DX_FN_BARRIER, args, 2);
}

// One physical lane owns (n, n+32). Keep a shared heap, control graph
// and multi-result pool, with independent SSA maps and builtins.
typedef struct {
  DxVal *vmap, *inst_carry, *v_wb_lo, *v_wb_hi, *v_view_cls;
  DxVal (*v_cb_vd)[4];
  int32_t *mres_idx;
  DxVal flat_tid, tid[3];
} DxHalf;

static void dxFlipHalf(DxEmit *e, DxHalf *h) {
  // The two halves use the same V2 IDs with different physical addresses.
  e->band_cache_n = 0;
#define SWAP_FIELD(field) do { __typeof__(h->field) tmp = h->field; h->field = e->field; e->field = tmp; } while (0)
  SWAP_FIELD(vmap);
  SWAP_FIELD(inst_carry);
  SWAP_FIELD(v_wb_lo);
  SWAP_FIELD(v_wb_hi);
  SWAP_FIELD(v_view_cls);
  SWAP_FIELD(v_cb_vd);
  SWAP_FIELD(mres_idx);
  SWAP_FIELD(flat_tid);
  for (int i = 0; i < 3; ++i) SWAP_FIELD(tid[i]);
#undef SWAP_FIELD
}

// Count lane-dependent V2 values per guest lane, including PHI operands
// on their incoming edges. Wave-uniform values are charged to headroom.
static unsigned dxPairUse(const V2Func *fn, uint64_t *row, uint32_t v, int add) {
  if (v >= fn->nval || fn->def_inst[v] >= fn->ninst) return 0;
  const V2Inst *in = &fn->insts[fn->def_inst[v]];
  if (in->uni >= V2_UNI_WAVE || (in->flags & V2_F_DEAD)) return 0;
  uint64_t bit = 1ull << (v & 63);
  if (((row[v/64] & bit) != 0) == add) return 0;
  row[v/64] ^= bit;
  return in->type == V2_T_U64 ? 2 : 1;
}
static unsigned dxPairPeak(const V2Func *fn) {
  size_t w = (fn->nval+63ull)/64u;
  if (!w || (fn->nblock+1ull)*w > 8u*1024*1024) return UINT32_MAX;
  uint64_t *row = calloc((fn->nblock+1ull)*w, sizeof *row);
  if (!row) return UINT32_MAX;
  uint64_t *ends = row+w;
  unsigned peak = 0;
  for (unsigned b=0;b<fn->nblock;b++) {
    const V2Block *bk=&fn->blocks[b];
    if (!bk->reachable) continue;
    for (unsigned j=0;j<bk->nphi;j++) {
      const V2Inst *ph=&fn->insts[bk->phis[j]];
      if (ph->flags & V2_F_DEAD) continue;
      for (unsigned a=0;a<ph->nargs;a++) {
        uint32_t pred=fn->phi_blks[ph->arg_off+a];
        if (pred>=fn->nblock) { free(row);return UINT32_MAX; }
        dxPairUse(fn, ends+pred*w,fn->args[ph->arg_off+a],1);
      }
    }
  }
  for (unsigned n=0; n<256;n++) {
    unsigned change=0;
    for (unsigned b=fn->nblock;b-- > 0;) {
      const V2Block *bk=&fn->blocks[b];
      if (!bk->reachable) continue;
      memcpy(row,ends+b*w,w*sizeof *row);
      unsigned count=0;
      for (size_t j=0;j<w;j++) {
        for (uint64_t x=row[j];x;x&=x-1) {
          uint32_t v=j*64+__builtin_ctzll(x);
          count += fn->insts[fn->def_inst[v]].type == V2_T_U64 ? 2 : 1;
        }
      }
      if (count>peak) peak=count;
      for (unsigned j=bk->ninst;j-- >0;) {
        const V2Inst *in=&fn->insts[bk->insts[j]];
        if (in->flags & V2_F_DEAD) continue;
        count -= dxPairUse(fn,row,in->dst,0);
        for (unsigned a=0;a<in->nargs;a++) count+=dxPairUse(fn,row,fn->args[in->arg_off+a],1);
        if (count>peak) peak=count;
      }
      for (unsigned j=0;j<bk->nphi;j++) dxPairUse(fn,row,fn->insts[bk->phis[j]].dst,0);
      for (unsigned j=0;j<bk->npred;j++) {
        if (bk->preds[j]>=fn->nblock) { free(row);return UINT32_MAX; }
        uint64_t *out=ends+bk->preds[j]*w;
        for (size_t k=0;k<w;k++) {
          if (row[k] & ~out[k]) change=1;
          out[k] |= row[k];
        }
      }
    }
    if (!change) { free(row);return peak; }
  }
  free(row);return UINT32_MAX;
}

static int dxPairExchangeHeavy(const V2Func *fn, unsigned live) {
  if (fn->uses_barriers) return 0;
  unsigned exchanges = 0;
  for (uint32_t i = 0; i < fn->ninst; ++i) {
    const V2Inst *u = &fn->insts[i];
    if (u->flags & V2_F_DEAD) continue;
    if (u->kind == V2_OP_BVH_INTERSECT) return 0;
    if (u->kind == V2_OP_ANY || u->kind == V2_OP_BALLOT ||
        u->kind == V2_OP_READFIRSTLANE || u->kind == V2_OP_READLANE) ++exchanges;
  }
  return dxPairExchangeBudget(live, fn->c->p->lds_bytes, exchanges, fn->nblock);
}

static int dxPairStart(DxEmit *e, DxHalf *h) {
  uint32_t nv = e->fn->nval + 1u;
  h->vmap = malloc(nv * sizeof *h->vmap);
  h->inst_carry = malloc((e->fn->ninst + 1u) * sizeof *h->inst_carry);
  h->v_wb_lo = malloc(nv * sizeof *h->v_wb_lo);
  h->v_wb_hi = malloc(nv * sizeof *h->v_wb_hi);
  h->v_view_cls = malloc(nv * sizeof *h->v_view_cls);
  h->v_cb_vd = malloc(nv * sizeof *h->v_cb_vd);
  h->mres_idx = malloc(nv * sizeof *h->mres_idx);
  if (!h->vmap || !h->inst_carry || !h->v_wb_lo || !h->v_wb_hi ||
      !h->v_view_cls || !h->v_cb_vd || !h->mres_idx) return 0;
  for (uint32_t i = 0; i < nv; ++i) {
    h->vmap[i] = h->v_wb_lo[i] = h->v_wb_hi[i] = h->v_view_cls[i] = DX_VAL_NONE;
    h->mres_idx[i] = -1;
    for (uint32_t j = 0; j < 4; ++j) h->v_cb_vd[i][j] = DX_VAL_NONE;
  }
  for (uint32_t i = 0; i < e->fn->ninst; ++i) h->inst_carry[i] = DX_VAL_NONE;
  h->tid[0] = h->tid[1] = h->tid[2] = DX_VAL_NONE;
  dxilSetBlock(e->m, e->prologue_bb);
  DxVal phys = dxGetFlatTid(e);
  DxVal base = dxilBinop(e->m, DX_TY_I32, DX_BIN_AND, phys, dxilConstI32(e->m, ~31u), 0);
  e->flat_tid = dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, phys, base, 0);
  h->flat_tid = dxilBinop(e->m, DX_TY_I32, DX_BIN_ADD, e->flat_tid, dxilConstI32(e->m, 32u), 0);
  return 1;
}

static DxVal dxPairMask(DxilMod *m, DxVal pred) {
  DxVal ba[] = {dxilConstI32(m, DXOP_WAVE_BALLOT), pred};
  return dxilExtractElem(m, DX_TY_I32, dxilCall(m, DX_FN_WAVE_BALLOT, ba, 2), dxilConstI32(m, 0));
}

static DxVal dxPairExchange(DxEmit *e, unsigned kind, DxVal lo, DxVal hi, DxVal arg, DxVal arg_hi) {
  DxilMod *m = e->m;
  dxilAddSfi0(m, DX_SFI_WAVE_OPS);
  DxVal zero = dxilConstI32(m, 0);
  if (kind == V2_OP_ANY) {
    DxVal a[] = {dxilConstI32(m, DXOP_WAVE_ANY_TRUE), dxilBinop(m, DX_TY_I1, DX_BIN_OR, lo, hi, 0)};
    return dxilCall(m, DX_FN_WAVE_ANY_TRUE, a, 2);
  }
  if (kind == V2_OP_BALLOT) {
    dxilAddSfi0(m, DX_SFI_INT64_OPS);
    lo = dxilCast(m, DX_TY_I64, DX_CAST_ZEXT, dxPairMask(m, lo));
    hi = dxilCast(m, DX_TY_I64, DX_CAST_ZEXT, dxPairMask(m, hi));
    hi = dxilBinop(m, DX_TY_I64, DX_BIN_SHL, hi, dxilConstI64(m, 32), 0);
    return dxilBinop(m, DX_TY_I64, DX_BIN_OR, lo, hi, 0);
  }
  if (kind == V2_OP_PIXEL_REDUCE) {
    if (arg >= 8u) { dxFail(e, "bad paired reduction"); return zero; }
    DxVal combined;
    if (arg < 4u) {
      static const unsigned cmp[] = {DX_ICMP_ULT, DX_ICMP_UGT, DX_ICMP_SLT, DX_ICMP_SGT};
      combined = dxilSelect(m, DX_TY_I32, dxilCmp(m, cmp[arg], lo, hi), lo, hi);
    } else {
      static const unsigned bin[] = {DX_BIN_OR, DX_BIN_AND, DX_BIN_XOR, DX_BIN_ADD};
      combined = dxilBinop(m, DX_TY_I32, bin[arg - 4u], lo, hi, 0);
    }
    DxVal a[] = {dxilConstI32(m, DXOP_WAVE_READ_FIRST), combined};
    return dxilCall(m, DX_FN_WAVE_READ_FIRST_I32, a, 2);
  }
  DxVal use_hi, lane;
  if (kind == V2_OP_READLANE) {
    use_hi = dxilCmp(m, DX_ICMP_NE, dxilBinop(m, DX_TY_I32, DX_BIN_AND, arg, dxilConstI32(m, 32), 0), zero);
    lane = dxilBinop(m, DX_TY_I32, DX_BIN_AND, arg, dxilConstI32(m, 31), 0);
  } else if (arg != DX_VAL_NONE) {
    DxVal ml = dxPairMask(m, arg), mh = dxPairMask(m, arg_hi);
    use_hi = dxilBinop(m, DX_TY_I1, DX_BIN_AND, dxilCmp(m, DX_ICMP_EQ, ml, zero), dxilCmp(m, DX_ICMP_NE, mh, zero), 0);
    DxVal mask = dxilSelect(m, DX_TY_I32, use_hi, mh, ml);
    lane = dxilSelect(m, DX_TY_I32, dxilCmp(m, DX_ICMP_NE, mask, zero), dxCallUnaryBits(e, DXOP_FIRSTBIT_LO, mask), zero);
  } else {
    use_hi = dxilConstI1(m, false);
    lane = zero;
  }
  // The index and half are uniform. Select the source first, then shuffle once.
  DxVal ra[] = {dxilConstI32(m, DXOP_WAVE_READ_LANE), dxilSelect(m, DX_TY_I32, use_hi, hi, lo), lane};
  return dxilCall(m, DX_FN_WAVE_READ_LANE_I32, ra, 3);
}

// apart: the lanes of the wave come one by one (one lane a thread), so they meet before the chip's group is asked.
// LEAN_TURNS: every lane of a half holds the same mask, so one word for each half is enough. The places are put right and the second barriers dropped by dxilAskOnce when the program is complete.
static DxVal dxTgAsk(DxEmit *e, unsigned kind, DxVal v) {
  DxilMod *m = e->m;
  const uint32_t base = (e->fn->c->p->lds_bytes + 3u) / 4u;
  if (e->nask == e->cap_ask) {
    const uint32_t cap = e->cap_ask ? e->cap_ask * 2u : 32u;
    DxAsk *p = realloc(e->asks, cap * sizeof *p);
    if (!p) { dxFail(e, "questions oom"); return DX_VAL_NONE; }
    e->asks = p; e->cap_ask = cap;
  }
  if (base + 2u > 8192u || dxilSetLdsWords(m, base + 2u)) { dxFail(e, "tg64 scratch"); return DX_VAL_NONE; }
  dxilAddSfi0(m, DX_SFI_WAVE_OPS);
  const DxVal zero = dxilConstI32(m, 0u);
  DxAsk q;
  const DxVal half = dxilBinop(m, DX_TY_I32, DX_BIN_LSHR, dxGetFlatTid(e), dxilConstI32(m, 5u), 0);
  q.at = dxilBinop(m, DX_TY_I32, DX_BIN_ADD, half, dxilConstI32(m, base), 0);
  dxilLdsStore(m, q.at, dxPairMask(m, v));
  dxTgSync(m); q.meet = dxilInstCount(m) - 1u;
  q.lo = dxilLdsLoad(m, dxilConstI32(m, base));
  q.hi = dxilLdsLoad(m, dxilConstI32(m, base + 1u));
  dxTgSync(m); q.again = dxilInstCount(m) - 1u;
  e->asks[e->nask++] = q;
  if (kind == V2_OP_ANY) return dxilCmp(m, DX_ICMP_NE, dxilBinop(m, DX_TY_I32, DX_BIN_OR, q.lo, q.hi, 0), zero);
  dxilAddSfi0(m, DX_SFI_INT64_OPS);
  const DxVal hi = dxilBinop(m, DX_TY_I64, DX_BIN_SHL, dxilCast(m, DX_TY_I64, DX_CAST_ZEXT, q.hi), dxilConstI64(m, 32), 0);
  return dxilBinop(m, DX_TY_I64, DX_BIN_OR, dxilCast(m, DX_TY_I64, DX_CAST_ZEXT, q.lo), hi, 0);
}

static DxVal dxTgExchange(DxEmit *e, unsigned kind, DxVal v, DxVal arg, int apart) {
  if ((dxLean() & LEAN_TURNS) && e->fn->c->p->stage != GPU_MESH && e->fn->c->p->lds_bytes <= 32000u && (kind == V2_OP_ANY || kind == V2_OP_BALLOT)) return dxTgAsk(e, kind, v);
  DxilMod *m = e->m;
  uint32_t base = (e->fn->c->p->lds_bytes + 3u) / 4u;
  int first = kind == V2_OP_READFIRSTLANE && arg != DX_VAL_NONE;
  int mesh = e->fn->c->p->stage == GPU_MESH;
  uint32_t words = mesh ? 256u : base + (first ? 128u : 64u);
  if (words > 8192u || dxilSetLdsWords(m, words)) { dxFail(e, "tg64 scratch"); return DX_VAL_NONE; }
  DxVal tid = dxGetFlatTid(e), start = dxilConstI32(m, base);
  if (mesh) {
    if (e->ms_ngates == 128) { dxFail(e, "mesh exchange count"); return DX_VAL_NONE; }
    unsigned gate = dxilAddBlock(m);
    dxilBr(m, gate);
    dxilSetBlock(m, gate);
    e->ms_gates[e->ms_ngates++] = gate;
    start = dxilBinop(m, DX_TY_I32, DX_BIN_AND, tid, dxilConstI32(m, 64), 0);
    start = dxilBinop(m, DX_TY_I32, DX_BIN_SHL, start, dxilConstI32(m, 1), 0);
    tid = dxilBinop(m, DX_TY_I32, DX_BIN_AND, tid, dxilConstI32(m, 63), 0);
    if (apart) dxTgSync(m);
  }
  DxVal mid = mesh ? dxilBinop(m, DX_TY_I32, DX_BIN_ADD, start, dxilConstI32(m, 32), 0) : dxilConstI32(m, base+32);
  DxVal self = dxilBinop(m, DX_TY_I32, DX_BIN_ADD, start, tid, 0);
  DxVal zero = dxilConstI32(m, 0u), idx = start;
  if (first || kind == V2_OP_ANY || kind == V2_OP_BALLOT) {
    dxilAddSfi0(m, DX_SFI_WAVE_OPS);
    DxVal ba[] = {dxilConstI32(m, DXOP_WAVE_BALLOT), first ? arg : v};
    DxVal mask = dxilExtractElem(m, DX_TY_I32, dxilCall(m, DX_FN_WAVE_BALLOT, ba, 2), zero);
    if (first) {
      dxilLdsStore(m, dxilBinop(m, DX_TY_I32, DX_BIN_ADD, self, dxilConstI32(m, 64), 0), mask);
    } else v = mask;
  }
  dxilLdsStore(m, self, v);
  dxTgSync(m);
  DxVal result;
  if (kind == V2_OP_ANY || kind == V2_OP_BALLOT || kind == V2_OP_PIXEL_REDUCE) {
    DxVal lo = dxilLdsLoad(m, start), hi = dxilLdsLoad(m, mid);
    if (kind == V2_OP_PIXEL_REDUCE) {
      // optComputeSimdReduce combined the reads of lanes 0 and 32.
      // The reduction code is an immediate, never a DXIL value.
      unsigned op = arg;
      if (op < 4u) {
        static const unsigned cmp[] = {DX_ICMP_ULT, DX_ICMP_UGT, DX_ICMP_SLT, DX_ICMP_SGT};
        result = dxilSelect(m, DX_TY_I32, dxilCmp(m, cmp[op], lo, hi), lo, hi);
      } else {
        static const unsigned bin[] = {DX_BIN_OR, DX_BIN_AND, DX_BIN_XOR, DX_BIN_ADD};
        result = dxilBinop(m, DX_TY_I32, bin[op - 4u], lo, hi, 0);
      }
    } else if (kind == V2_OP_ANY) {
      result = dxilCmp(m, DX_ICMP_NE, dxilBinop(m, DX_TY_I32, DX_BIN_OR, lo, hi, 0), zero);
    } else {
      dxilAddSfi0(m, DX_SFI_INT64_OPS);
      lo = dxilCast(m, DX_TY_I64, DX_CAST_ZEXT, lo);
      hi = dxilCast(m, DX_TY_I64, DX_CAST_ZEXT, hi);
      hi = dxilBinop(m, DX_TY_I64, DX_BIN_SHL, hi, dxilConstI64(m, 32), 0);
      result = dxilBinop(m, DX_TY_I64, DX_BIN_OR, lo, hi, 0);
    }
  } else {
    if (first) {
      DxVal lo = dxilLdsLoad(m, mesh ? dxilBinop(m, DX_TY_I32, DX_BIN_ADD, start, dxilConstI32(m,64), 0) : dxilConstI32(m, base + 64u));
      DxVal hi = dxilLdsLoad(m, mesh ? dxilBinop(m, DX_TY_I32, DX_BIN_ADD, mid, dxilConstI32(m,64), 0) : dxilConstI32(m, base + 96u));
      DxVal low = dxilCmp(m, DX_ICMP_NE, lo, zero);
      DxVal mask = dxilSelect(m, DX_TY_I32, low, lo, hi);
      DxVal part = dxilSelect(m, DX_TY_I32, low, start, mid);
      DxVal selected = dxilBinop(m, DX_TY_I32, DX_BIN_ADD, part, dxCallUnaryBits(e, DXOP_FIRSTBIT_LO, mask), 0);
      idx = dxilSelect(m, DX_TY_I32, dxilCmp(m, DX_ICMP_NE, mask, zero), selected, start);
    } else if (kind == V2_OP_READLANE) {
      DxVal lane = dxilBinop(m, DX_TY_I32, DX_BIN_AND, arg, dxilConstI32(m, 63), 0);
      idx = dxilBinop(m, DX_TY_I32, DX_BIN_ADD, start, lane, 0);
    }
    result = dxilLdsLoad(m, idx);
  }
  dxTgSync(m);
  if (mesh) {
    unsigned resume = dxilAddBlock(m);
    dxilBr(m, resume);
    dxilSetBlock(m, resume);
  }
  return result;
}

// Track only values known identical across the entire threadgroup at entry.
// In particular, wave-uniform by itself is insufficient. opt2's immutable
// descriptor/constant-buffer proof is required before following either load.
static int dxGroupEntryValue(const V2Func *fn, V2Val v, unsigned *budget) {
  if (!*budget || v >= fn->nval || fn->def_inst[v] >= fn->ninst) return 0;
  --*budget;
  const V2Inst *in = &fn->insts[fn->def_inst[v]];
  if (in->flags & (V2_F_DEAD | V2_F_COHERENT | V2_F_SIDE_FX)) return 0;
  if (in->kind == V2_OP_CONST) return 1;
  if (in->block != fn->rpo[0]) return 0;
  switch (in->kind) {
    case V2_OP_PARAM: {
      const gpuProgram *p = fn->c->p;
      for (uint32_t i = 0; i < p->ninit; ++i) {
        const gpuInit *g = &p->init[i];
        if (in->reg < 256u && !g->vgpr && in->reg >= g->reg && in->reg < g->reg + g->count)
          return g->kind == GPU_IN_USER || g->kind == GPU_IN_GROUP_ID || g->kind == GPU_IN_CONST;
      }
      return 0;
    }
    case V2_OP_NONHELPER: return fn->c->p->stage == GPU_COMPUTE;
    case V2_OP_SMEM_LOAD:
      if (!(in->flags & V2_F_RAW_DESC)) return 0;
      // fall through
    case V2_OP_CB_LOAD:
    case V2_OP_LOAD_CB:
      if (!(in->flags & V2_F_CONST_SPACE)) return 0;
      break;
    case V2_OP_SALU:
      if (in->aux0 >= V2_NSCALAR_ROWS || strcmp(v2ScalarRows[in->aux0].name, "s_mul_i32")) return 0;
      break;
    case V2_OP_RESULT_PART:
    case V2_OP_BOOL_AND:
    case V2_OP_CMP:
    case V2_OP_ANY:
      break;
    default: return 0;
  }
  for (unsigned i = 0; i < in->nargs; ++i)
    if (!dxGroupEntryValue(fn, fn->args[in->arg_off + i], budget)) return 0;
  return in->nargs != 0;
}

// Every reached merge (including the synthetic exit) must see the same
// last rendezvous. Visit each block on first arrival. Reject a backedge
// that changes its incoming site, even if it contains a single barrier.
static int dxBarrierPaths(const V2Func *fn, int entry_edge) {
  const uint32_t exit = fn->nblock;
  uint32_t *before = malloc((2ull * exit + 1) * sizeof *before);
  if (!before) return 0;
  uint32_t *work = before + exit + 1;
  for (uint32_t i = 0; i <= exit; ++i) before[i] = UINT32_MAX;
  const uint32_t entry = fn->rpo[0];
  before[entry] = 0;
  work[0] = entry;
  uint32_t n = 1;
  int ok = 1;
  while (ok && n) {
    const V2Block *b = &fn->blocks[work[--n]];
    uint32_t last = before[b->id];
    for (uint32_t k = 0; k < b->ninst; ++k) {
      const V2Inst *in = &fn->insts[b->insts[k]];
      if (in->kind == V2_OP_BARRIER && !(in->flags & V2_F_DEAD)) last = b->insts[k] + 1u;
    }
    for (unsigned s = 0; s < (b->nsucc ? b->nsucc : 1u); ++s) {
      if (b->id == entry && entry_edge >= 0 && s != (unsigned)entry_edge) continue;
      uint32_t next = b->nsucc ? (uint32_t)b->succ[s] : exit;
      if (before[next] == UINT32_MAX) {
        before[next] = last;
        if (next != exit) work[n++] = next;
      } else if (before[next] != last) { ok = 0; break; }
    }
  }
  free(before);
  return ok;
}

// A loop may cross a barrier if every choice of whether to reach that
// barrier is identical for the entire group. Begin with scalar expression
// cycles provisionally uniform, then propagate lane dependence to a fixed
// point. A divergent edge also taints PHIs through its postdominator.
static int dxGroupLoops(const V2Func *fn) {
  uint32_t nb = fn->nblock, nv = fn->nval;
  if (!nb || nb > 4096 || !nv || !fn->reducible) return 0;
  V2Func f = *fn;
  f.blocks = malloc(nb * sizeof *f.blocks);
  unsigned char *div = calloc((size_t)nv + 3ull * nb, 1);
  uint32_t *work = malloc(nb * sizeof *work);
  int ok = 0;
  if (!f.blocks || !div || !work) goto done;
  memcpy(f.blocks, fn->blocks, nb * sizeof *f.blocks);
  v2ComputePostDom(&f);
  unsigned char *seen = div + nv, *checked = seen + nb, *bar = checked + nb;
  for (uint32_t i = 0; i < fn->ninst; ++i) {
    const V2Inst *u = &fn->insts[i];
    if (u->flags & V2_F_DEAD) continue;
    if (u->kind == V2_OP_BARRIER && !(u->aux0 & 0x100u)) bar[u->block] = 1;
    if (u->dst >= nv) continue;
    unsigned budget = 1;
    if (u->kind == V2_OP_PHI || u->kind == V2_OP_CONST ||
        u->kind == V2_OP_SALU || u->kind == V2_OP_CMP ||
        u->kind == V2_OP_NONHELPER || u->kind == V2_OP_ANY ||
        u->kind == V2_OP_RESULT_PART ||
        ((u->kind == V2_OP_LOAD_CB || u->kind == V2_OP_CB_LOAD ||
          (u->kind == V2_OP_SMEM_LOAD && (u->flags & V2_F_RAW_DESC))) &&
         (u->flags & V2_F_CONST_SPACE) && !(u->flags & (V2_F_COHERENT|V2_F_SIDE_FX))) ||
        (u->kind >= V2_OP_BOOL_NOT && u->kind <= V2_OP_BOOL_XNOR) ||
        (u->kind == V2_OP_PARAM && dxGroupEntryValue(fn, u->dst, &budget))) continue;
    div[u->dst] = 1;
  }
  for (unsigned iter = 0; iter < 64; ++iter) {
    int changed = 0;
    for (uint32_t i = 0; i < fn->ninst; ++i) {
      const V2Inst *u = &fn->insts[i];
      if ((u->flags & V2_F_DEAD) || u->dst >= nv || div[u->dst]) continue;
      for (uint32_t k = 0; k < u->nargs; ++k) {
        V2Val v = fn->args[u->arg_off + k];
        if (v >= nv || div[v]) { div[u->dst] = 1; changed = 1; break; }
      }
    }
    for (uint32_t i = 0; i < nb; ++i) {
      const V2Block *root = &f.blocks[i];
      if (root->nsucc != 2 || checked[i] || !root->reachable) continue;
      if (!root->ninst) goto done;
      const V2Inst *br = &fn->insts[root->insts[root->ninst - 1]];
      if (br->kind != V2_OP_BRANCH || br->nargs != 1) goto done;
      V2Val v = fn->args[br->arg_off];
      if (v < nv && !div[v]) continue;
      checked[i] = 1;
      memset(seen, 0, nb);
      unsigned n = 0;
      for (unsigned k = 0; k < 2; ++k) {
        uint32_t b = root->succ[k];
        if (b >= nb) goto done;
        if (!seen[b]) { seen[b] = 1; work[n++] = b; }
      }
      while (n) {
        uint32_t b = work[--n];
        const V2Block *bb = &f.blocks[b];
        for (unsigned k = 0; k < bb->nphi; ++k) {
          V2Val phi = fn->insts[bb->phis[k]].dst;
          if (phi >= nv) goto done;
          if (!div[phi]) { div[phi] = 1; changed = 1; }
        }
        if ((int32_t)b == root->ipdom) continue;
        if (bar[b]) goto done;
        for (unsigned k = 0; k < bb->nsucc; ++k) {
          uint32_t to = bb->succ[k];
          if (to >= nb) goto done;
          if (!seen[to]) { seen[to] = 1; work[n++] = to; }
        }
      }
    }
    if (!changed) { ok = 1; break; }
  }
done:
  free(f.blocks);
  free(div);
  free(work);
  return ok;
}

static int dxBarriersConverge(const V2Func *fn) {
  if (dxBarrierPaths(fn, -1)) return 1;
  const V2Block *entry = &fn->blocks[fn->rpo[0]];
  if (fn->wave64 || entry->npred || entry->nsucc != 2 || !entry->ninst) return 0;
  const V2Inst *br = &fn->insts[entry->insts[entry->ninst - 1]];
  if (br->kind != V2_OP_BRANCH || br->nargs != 1u) return 0;
  unsigned budget = 64;
  return dxGroupEntryValue(fn, fn->args[br->arg_off], &budget) &&
         dxBarrierPaths(fn, 0) && dxBarrierPaths(fn, 1);
}

// Keep guest exports private until *all* guest paths, including culled
// paths, reach the common output block. A read-only mesh with no LDS
// has no other communication across s_barrier. No group rendezvous is
// emitted in guest control flow, including the early cull path.
static int dxMeshEligible(const V2Func *fn, uint32_t threads) {
  const gpuProgram *p = fn->c->p;
  if ((p->flags & GPU_F_UNLINKED) || !fn->c->compactAttrs || p->nattr > 32 || (p->clip_control & ~0xc000ffu) ||
      ((p->clip_control & 15u) && !(p->clip_control & (1u << 22))) ||
      ((p->clip_control & 240u) && !(p->clip_control & (1u << 23))) ||
      p->payload_bytes || p->lds_bytes || fn->uses_lds ||
      fn->c->memWritten || !fn->wave64 || threads != 128 ||
      p->mesh_vertices != 128 || p->mesh_primitives != 128 || p->mesh_topology != 2) return 0;
  unsigned sends = 0;
  for (uint32_t i = 0; i < fn->ninst; ++i) {
    const V2Inst *in = &fn->insts[i];
    if (in->flags & V2_F_DEAD) continue;
    switch (in->kind) {
      case V2_OP_SENDMSG: sends++; break;
      case V2_OP_LDS_OP:
        if (in->aux1 != 1u) return 0; // ds_swizzle_b32 is a register shuffle.
        break;
      case V2_OP_BUF_STORE: case V2_OP_BUF_ATOMIC: case V2_OP_BD_STORE:
      case V2_OP_GLOBAL_STORE: case V2_OP_GLOBAL_ATOMIC: return 0;
      case V2_OP_IMG_OP: {
        const char *name = fn->c->op[in->aux0].i.row->name;
        if (strstr(name, "store") || strstr(name, "atomic")) return 0;
        break;
      }
      default: break;
    }
  }
  return sends == 1;
}

// Hardware indirect arguments can be in a clamped scratch buffer rather
// than a guest window. Use a bounded SRV of the exact buffer Metal sees.
// The 1D case never needs to fetch a grid extent.
static DxVal dxMeshNumber(DxEmit *e) {
  DxilMod *m = e->m;
  DxVal at[3], dim[2], z = dxilConstI32(m, 0);
  for (unsigned k = 0; k < 3; k++)
    at[k] = dxilBinop(m, DX_TY_I32, DX_BIN_ADD, dxGetGroupId(e, k), dxGetUserWord(e, 104 + k), 0);
  DxVal count[2] = {dxGetUserWord(e, 117), dxGetUserWord(e, 118)};
  DxVal addr = dxilBinop(m, DX_TY_I32, DX_BIN_OR, dxGetUserWord(e, 120), dxGetUserWord(e, 121), 0);
  DxVal yz = dxilBinop(m, DX_TY_I32, DX_BIN_OR, at[1], at[2], 0);
  uint32_t start = dxilCurBlock(m), multi = dxilAddBlock(m), ind = dxilAddBlock(m);
  uint32_t calc = dxilAddBlock(m), end = dxilAddBlock(m);
  dxilCondBr(m, dxilCmp(m, DX_ICMP_EQ, yz, z), end, multi);
  dxilSetBlock(m, multi);
  dxilCondBr(m, dxilCmp(m, DX_ICMP_NE, addr, z), ind, calc);
  dxilSetBlock(m, ind);
  DxVal h = dxGetResHandle(e, 0xffffu, DX_BIND_MESH_GRID, 0, 0);
  DxVal args[] = {dxilConstI32(m, DXOP_RAW_BUF_LOAD), h, z, dxilConstUndef(m, DX_TY_I32),
                  dxilConstI8(m, 3), dxilConstI32(m, 4)};
  DxVal grid = dxilCall(m, DX_FN_RAW_BUF_LOAD_I32, args, 6);
  DxVal ext[] = {dxilExtract(m, DX_TY_I32, grid, 0), dxilExtract(m, DX_TY_I32, grid, 1)};
  dxilBr(m, calc);
  dxilSetBlock(m, calc);
  for (unsigned k = 0; k < 2; k++) {
    dim[k] = dxilPhi(m, DX_TY_I32);
    dxilPhiAdd(m, dim[k], count[k], multi);
    dxilPhiAdd(m, dim[k], ext[k], ind);
  }
  DxVal num = at[2];
  for (int k = 1; k >= 0; k--)
    num = dxilBinop(m, DX_TY_I32, DX_BIN_ADD, at[k], dxilBinop(m, DX_TY_I32, DX_BIN_MUL, dim[k], num, 0), 0);
  dxilBr(m, end);
  dxilSetBlock(m, end);
  DxVal result = dxilPhi(m, DX_TY_I32);
  dxilPhiAdd(m, result, at[0], start);
  dxilPhiAdd(m, result, num, calc);
  return result;
}

static DxVal dxMeshSlot(DxilMod *m, unsigned initial) {
  DxVal slot = dxilAllocaI32(m);
  dxilStoreI32(m, slot, dxilConstI32(m, initial));
  return slot;
}

// Width order matches the Metal mesh vertex layout. Store raw bits until
// the final emission so a flat read and both halves can share a parameter.
static void dxMeshOutput(DxEmit *e, const char *name, unsigned sem, unsigned src, unsigned first,
                         unsigned width, unsigned half, int paired, unsigned *bytes) {
  if (e->ms_nout >= DX_MS_SIGS || !width || width > 4 || first + width > 4) {
    dxFail(e, "mesh signature size"); return;
  }
  unsigned kind = src == 0 ? 3 : src <= 2 ? 6 : 0;
  unsigned id = e->ms_nout++;
  unsigned sig = dxilAddOutputSig(e->m, name, sem, half ? 8 : 9, kind, width, id, 0, (1u << width)-1);
  e->ms_out[id] = (DxMeshElement){src, first, width, half, sig};
  unsigned size = (width == 3 ? 4 : width) * (half ? 2 : 4);
  *bytes = ((*bytes + size - 1) & ~(size - 1)) + size;
  if (half) dxilAddSfi0(e->m, DX_SFI_NATIVE_16BIT);
  if (src < DX_MS_ZERO) for (int h = 0; h <= paired; ++h)
    for (unsigned i = first; i < first + width; ++i)
      if (e->ms_raw[h][src][i] == DX_VAL_NONE) e->ms_raw[h][src][i] = dxMeshSlot(e->m, 0);
}

static void dxMeshInit(DxEmit *e, gpuReflect *r, int paired) {
  DxilMod *m = e->m;
  const C *c = e->fn->c;
  const gpuProgram *p = c->p;
  e->ms_exit = dxilAddBlock(m);
  if (p->stage == GPU_MESH) {
    if (dxilSetLdsWords(m, 2)) dxFail(e, "mesh allocation scratch");
    e->ms_count = dxMeshSlot(m, 0);
    for (int h = 0; h <= paired; ++h) e->ms_prim[h] = dxMeshSlot(m, 0x80000000u);
  }
  memset(e->ms_raw, 0xff, sizeof e->ms_raw);
  unsigned bytes = 0, source[3][32];
  for (unsigned h = 0; h < 3; h++) for (unsigned i = 0; i < 32; i++) source[h][i] = DX_MS_ZERO;
  for (unsigned i = 0; i < p->nattr; i++) {
    unsigned sem = p->attr[i].semantic;
    if (sem >= 32) { dxFail(e, "mesh attribute semantic"); return; }
    if (source[0][sem] == DX_MS_ZERO) source[0][sem] = 3+i;
    if (p->attr[i].linear) source[1][sem] = 3+i;
    if (p->attr[i].sample) source[2][sem] = 3+i;
  }
  dxMeshOutput(e, "SV_Position", 0, 0, 0, 4, 0, paired, &bytes);
  unsigned split = compactSplitMask(c);
  const unsigned order[] = {4, 2, 1, 3};
  for (unsigned j = 0; j < 4; j++) {
    unsigned width = order[j];
    for (unsigned sem = 0; sem < 32; sem++) if ((c->extraAttrMask >> sem) & 1u) {
      unsigned w = (c->attrWidthA >> (2*sem)) & 3;
      int z = (split >> sem) & 1u;
      if (w && width == (w == 1 || z ? 2u : w+1))
        dxMeshOutput(e, "A", sem, source[0][sem], 0, width, 0, paired, &bytes);
      if (z && width == 1) dxMeshOutput(e, "Z", sem, source[0][sem], 2, 1, 0, paired, &bytes);
    }
    if (width == 4) for (unsigned sem = 0; sem < 32; sem++) {
      if ((c->extraAttrLMask >> sem) & 1u) dxMeshOutput(e, "L", sem, source[1][sem], 0, 4, 1, paired, &bytes);
      if ((c->extraAttrHMask >> sem) & 1u) dxMeshOutput(e, "H", sem, source[2][sem], 0, 4, 2, paired, &bytes);
    }
    for (unsigned k = 0; k < 2; k++) {
      unsigned mask = (p->clip_control & (1u << (22+k))) ? ((p->clip_control >> (4*k)) & 15u) : 0u;
      if (mask && mask != (1u << __builtin_popcount(mask))-1) { dxFail(e, "sparse mesh clip"); return; }
      if ((unsigned)__builtin_popcount(mask) == width)
        dxMeshOutput(e, "SV_ClipDistance", k, 1+k, 0, width, 0, paired, &bytes);
    }
  }
  if (p->stage == GPU_VERTEX) {
    unsigned row = e->ms_nout;
    for (unsigned k = 0; k < 2; ++k) {
      const char *name = k ? "SV_InstanceID" : "SV_VertexID";
      unsigned sig = dxilAddInputSig(m, name, 0, 5, 1+k, 0, 1, k, 0, 1);
      DxVal args[] = {dxilConstI32(m, DXOP_LOAD_INPUT), dxilConstI32(m, sig),
                      dxilConstI32(m, 0), dxilConstI8(m, 0), dxilConstUndef(m, DX_TY_I32)};
      e->vs_id[k] = dxilCall(m, DX_FN_LOAD_INPUT_I32, args, 5);
      if ((p->clip_control >> (18+k)) & 1u) {
        e->vs_index[k] = dxMeshSlot(m, 0);
        e->vs_index_sig[k] = dxilAddOutputSig(m, k ? "SV_ViewportArrayIndex" : "SV_RenderTargetArrayIndex",
                                              0, 5, 4+k, 1, row++, 0, 1);
        dxilAddSfi0(m, DX_SFI_VPRT_ANY_STAGE);
      }
    }
    return;
  }
  bytes = ((bytes + 15) & ~15u) * ((p->mesh_vertices+3) & ~3u);
  if (bytes > 32768) dxFail(e, "mesh output >32 KiB");
  if (r) {
    r->mesh_vertices = p->mesh_vertices;
    r->mesh_primitives = p->mesh_primitives;
    r->mesh_output_bytes = bytes;
  }
}

static void dxMeshExport(DxEmit *e, const V2Inst *in, int h) {
  unsigned target = in->aux0 & 63, mask = (in->aux0 >> 8) & 15;
  const V2Val *av = &e->fn->args[in->arg_off];
  const gpuProgram *p = e->fn->c->p;
  unsigned src = 0;
  if (in->aux0 & (1u << 12)) { dxFail(e, "compressed mesh export"); return; }
  if (p->stage == GPU_VERTEX && target >= 13 && target <= 15 &&
      (p->clip_control & ((1u << 24) | 0x1f0000u))) {
    if (target == 13) {
      for (unsigned k = 0; k < 2; ++k) if ((mask & 4) && ((p->clip_control >> (18+k)) & 1u)) {
        DxilMod *m = e->m;
        DxVal v = dxGetVal(e, av[2]);
        if (k) v = dxilBinop(m, DX_TY_I32, DX_BIN_LSHR, v, dxilConstI32(m, 16), 0);
        v = dxilBinop(m, DX_TY_I32, DX_BIN_AND, v, dxilConstI32(m, k ? 15 : 2047), 0);
        DxVal slot = e->vs_index[k];
        dxilStoreI32(m, slot, dxilSelect(m, DX_TY_I32, dxGetVal(e, av[4]), v, dxilLoadI32(m, slot)));
      }
      return;
    }
    --target;
  }
  if (p->stage == GPU_VERTEX && target == 20) { dxFail(e, "VS primitive export"); return; }
  if (target >= 32) {
    if (target-32 >= p->nattr) return;
    src = 3 + target-32;
  } else if (target == 13 || target == 14) {
    src = target-12 + !(p->clip_control & (1u << 22));
    if (src > 2 || !(p->clip_control & (1u << (21+src)))) { dxFail(e, "mesh clip export"); return; }
  } else if (target != 12 && (target != 20 || !(mask & 1))) { dxFail(e, "mesh export %u", target); return; }
  DxVal pred = dxGetVal(e, av[4]);
  for (unsigned k = 0; k < 4; k++) {
    if (target == 20 ? k != 0 : !(mask & (1u << k))) continue;
    DxVal slot = target == 20 ? e->ms_prim[h] : e->ms_raw[h][src][k];
    if (slot == DX_VAL_NONE) continue;
    dxilStoreI32(e->m, slot, dxilSelect(e->m, DX_TY_I32, pred, dxGetVal(e, av[k]), dxilLoadI32(e->m, slot)));
  }
}

static void dxWriteVertex(DxEmit *e, int h, DxVal tid) {
  DxilMod *m = e->m;
  DxVal z = dxilConstI32(m, 0);
  // MSC combines contiguous scalar stores into a single vector write.
  for (unsigned i = 0; i < e->ms_nout; i++) {
    const DxMeshElement *o = &e->ms_out[i];
    DxVal ch[4];
    for (unsigned k = 0; k < o->width; k++) {
      DxVal v = o->src == DX_MS_ZERO ? z : dxilLoadI32(m, e->ms_raw[h][o->src][o->first+k]);
      if (o->half == 2) v = dxilBinop(m, DX_TY_I32, DX_BIN_LSHR, v, dxilConstI32(m, 16), 0);
      ch[k] = o->half ? dxilCast(m, DX_TY_HALF, DX_CAST_BITCAST, dxilCast(m, DX_TY_I16, DX_CAST_TRUNC, v)) : dxAsF32(e,v);
    }
    for (unsigned k = 0; k < o->width; k++) {
      DxVal args[] = {dxilConstI32(m, DXOP_STORE_VERTEX_OUTPUT), dxilConstI32(m,o->sig), z, dxilConstI8(m,k), ch[k], tid};
      if (tid == DX_VAL_NONE) {
        args[0] = dxilConstI32(m, DXOP_STORE_OUTPUT);
        dxilCall(m, o->half ? DX_FN_STORE_OUTPUT_F16 : DX_FN_STORE_OUTPUT_F32, args, 5);
      } else dxilCall(m, o->half ? DX_FN_STORE_VERTEX_F16 : DX_FN_STORE_VERTEX_F32, args, 6);
    }
  }
}

static void dxVertexFinish(DxEmit *e) {
  DxilMod *m = e->m;
  dxilSetBlock(m, e->ms_exit);
  dxWriteVertex(e, 0, DX_VAL_NONE);
  for (unsigned k = 0; k < 2; ++k) if ((e->fn->c->p->clip_control >> (18+k)) & 1u) {
    DxVal args[] = {dxilConstI32(m, DXOP_STORE_OUTPUT), dxilConstI32(m, e->vs_index_sig[k]),
                    dxilConstI32(m, 0), dxilConstI8(m, 0), dxilLoadI32(m, e->vs_index[k])};
    dxilCall(m, DX_FN_STORE_OUTPUT_I32, args, 5);
  }
  dxilRetVoid(m);
}

static void dxMeshWrite(DxEmit *e, int h, DxVal tid, DxVal nv, DxVal np) {
  DxilMod *m = e->m;
  DxVal z = dxilConstI32(m, 0);
  uint32_t vert = dxilAddBlock(m), check = dxilAddBlock(m), prim = dxilAddBlock(m), end = dxilAddBlock(m);
  dxilCondBr(m, dxilCmp(m, DX_ICMP_ULT, tid, nv), vert, check);
  dxilSetBlock(m, vert);
  dxWriteVertex(e, h, tid);
  dxilBr(m, check);
  dxilSetBlock(m, check);
  dxilCondBr(m, dxilCmp(m, DX_ICMP_ULT, tid, np), prim, end);
  dxilSetBlock(m, prim);
  DxVal raw = dxilLoadI32(m, e->ms_prim[h]), cull = dxilCmp(m, DX_ICMP_SLT, raw, z);
  DxVal idx[] = {dxilConstI32(m, DXOP_EMIT_INDICES), tid, z, z, z};
  for (unsigned k = 0; k < 3; k++) {
    DxVal bits = dxilBinop(m, DX_TY_I32, DX_BIN_LSHR, raw, dxilConstI32(m, k * 10), 0);
    idx[2+k] = dxilBinop(m, DX_TY_I32, DX_BIN_AND, bits, dxilConstI32(m, 511), 0);
    cull = dxilBinop(m, DX_TY_I1, DX_BIN_OR, cull, dxilCmp(m, DX_ICMP_UGE, idx[2+k], nv), 0);
  }
  for (unsigned k = 2; k < 5; k++) idx[k] = dxilSelect(m, DX_TY_I32, cull, z, idx[k]);
  dxilCall(m, DX_FN_EMIT_INDICES, idx, 5);
  dxilBr(m, end);
  dxilSetBlock(m, end);
}

static void dxMeshFinish(DxEmit *e, const DxHalf *high) {
  DxilMod *m = e->m;
  const gpuProgram *p = e->fn->c->p;
  dxilSetBlock(m, e->ms_exit);
  DxVal tid = dxGetFlatTid(e), z = dxilConstI32(m, 0), one = dxilConstI32(m, 1);
  // One packed allocation word per guest wave. The wave that didn't
  // execute GS_ALLOC_REQ publishes zero, including on an early END.
  uint32_t publish = dxilAddBlock(m), sync = dxilAddBlock(m);
  DxVal lane = dxilBinop(m, DX_TY_I32, DX_BIN_AND, tid, dxilConstI32(m, 63), 0);
  dxilCondBr(m, dxilCmp(m, DX_ICMP_EQ, lane, z), publish, sync);
  dxilSetBlock(m, publish);
  DxVal wave = dxilBinop(m, DX_TY_I32, DX_BIN_LSHR, tid, dxilConstI32(m, 6), 0);
  dxilLdsStore(m, wave, dxilLoadI32(m, e->ms_count));
  dxilBr(m, sync);
  dxilSetBlock(m, sync);
  dxTgSync(m);
  DxVal packed = dxilBinop(m, DX_TY_I32, DX_BIN_OR, dxilLdsLoad(m, z), dxilLdsLoad(m, one), 0);
  DxVal mask = dxilConstI32(m, 0x7ff);
  DxVal nv = dxilBinop(m, DX_TY_I32, DX_BIN_AND, packed, mask, 0);
  DxVal np = dxilBinop(m, DX_TY_I32, DX_BIN_LSHR, packed, dxilConstI32(m, 12), 0);
  np = dxilBinop(m, DX_TY_I32, DX_BIN_AND, np, mask, 0);
  nv = dxCallBinI32(e, DXOP_UMIN, nv, dxilConstI32(m, p->mesh_vertices));
  np = dxCallBinI32(e, DXOP_UMIN, np, dxilConstI32(m, p->mesh_primitives));
  np = dxilSelect(m, DX_TY_I32, dxilCmp(m, DX_ICMP_EQ, nv, z), z, np);
  DxVal counts[] = {dxilConstI32(m, DXOP_SET_MESH_OUTPUT_COUNTS), nv, np};
  dxilCall(m, DX_FN_SET_MESH_OUTPUT_COUNTS, counts, 3);
  dxMeshWrite(e, 0, tid, nv, np);
  if (high) dxMeshWrite(e, 1, high->flat_tid, nv, np);
  dxilRetVoid(m);
}

// R86-61 diagnostics (XNATIVE_GPUC_OPT_DIAG=1): DXIL selects attributed to the V2 instruction (and guest opcode) whose
// lowering requested them. Stats only.
typedef struct { const char *nm[512]; uint32_t n[512]; uint32_t cnt; uint32_t by_kind[96]; uint32_t mark; int on; } DxSelDiag;
static void dxSelDiagNote(DxSelDiag *d, const V2Func *fn, const V2Inst *in) {
  if (!d->on) return;
  uint32_t dlt = g_dxil_diag_nsel - d->mark; d->mark = g_dxil_diag_nsel;
  if (!dlt) return;
  uint32_t k = in ? in->kind : 95u; if (k > 95u) k = 95u;
  d->by_kind[k] += dlt;
  const char *nm = (in && in->src_op != UINT32_MAX && fn->c && in->src_op < fn->c->nop) ? fn->c->op[in->src_op].i.row->name : "-";
  char key[96]; snprintf(key, sizeof key, "%u:%s", k, nm);
  for (uint32_t i = 0; i < d->cnt; i++) if (d->nm[i] && !strcmp(d->nm[i], key)) { d->n[i] += dlt; return; }
  if (d->cnt < 512u) { d->nm[d->cnt] = strdup(key); d->n[d->cnt++] = dlt; }
}
static void dxSelDiagDump(DxSelDiag *d, const V2Func *fn) {
  if (!d->on) return;
  uint32_t tot = 0; for (int k = 0; k < 96; k++) tot += d->by_kind[k];
  fprintf(stderr, "[DXSEL61 w=%u stage=%d] total=%u by_kind:", fn->c->p->words, (int)fn->c->p->stage, tot);
  for (int k = 0; k < 96; k++) if (d->by_kind[k]) fprintf(stderr, " %d=%u", k, d->by_kind[k]);
  fprintf(stderr, "\n  top:");
  for (int r = 0; r < 24; r++) {
    uint32_t bi = UINT32_MAX, bn = 0;
    for (uint32_t i = 0; i < d->cnt; i++) if (d->n[i] > bn) { bn = d->n[i]; bi = i; }
    if (bi == UINT32_MAX) break;
    fprintf(stderr, " %s=%u", d->nm[bi], bn); d->n[bi] = 0;
  }
  fprintf(stderr, "\n");
  for (uint32_t i = 0; i < d->cnt; i++) free((void *)d->nm[i]);
}

#include "dxil_alone.h"
#include "dxil_table.h"
unsigned gpuc2OwnAsks(const V2Func *fn, uint8_t *own) { return dxOwnAsks(fn, own); }

static void dxFreeKeep(uint8_t **p) { free(*p); }
// Which image reads need a fence in front, for the programs of xn_tex_fence.h (GPU_F_TEX_FENCE): those a write to the same view can reach with no fence between. The GPU gives such a
// read what stood there before the shader began, also for the pixel the same lane has just written. The console needs a wait there only between lanes, so the game's own waits
// (V2_OP_FENCE) are not enough to go by: CS_CompositeSimDataIntoOutputTexture writes and reads back without one. Only views known to be the same count: a picture picked at run time (shadow maps, the
// scene's textures) is not taken for one the shader writes.
// Marks only grow, and a marked read clears what was written; when no unmarked read sees a write any more, the marks are complete.
static int dxTexFences(DxEmit *e, const uint8_t *skip_inst) {
  const V2Func *fn = e->fn;
  struct { uint32_t s, off; uint16_t uw; } view[32];
  uint32_t nview = 0u, *out = NULL;
  uint8_t *bit = calloc((size_t)fn->ninst + 1u, 1u), *mark = calloc((size_t)fn->ninst + 1u, 1u);   // bit: 0 nothing to look at, else 1 + number of the view; 64 = write
  out = calloc((size_t)fn->nblock + 1u, sizeof *out);
  if (!bit || !mark || !out) { free(bit); free(mark); free(out); return 0; }
  for (uint32_t i = 0; i < fn->ninst; i++) {
    const V2Inst *in = &fn->insts[i];
    if (skip_inst[i] || in->kind != V2_OP_IMG_OP || in->nargs < 1u) continue;
    const char *nm = fn->c->op[in->aux0].i.row->name;
    const int wr = !strncmp(nm, "image_store", 11) || !strncmp(nm, "image_atomic", 12);
    if (!wr && strncmp(nm, "image_load", 10) && strncmp(nm, "image_sample", 12) && strncmp(nm, "image_gather", 12)) continue;
    const V2Val vv = fn->args[in->arg_off];
    const uint32_t s = vv < fn->nval ? e->v_bp_slot[vv] : UINT32_MAX;
    if (s == UINT32_MAX || s == DX_SLOT_DYN || s == 0xfffffffeu) continue;
    const uint16_t uw = s == 0xfffeu ? e->v_raw_uw[vv] : 0xffffu;
    const uint32_t off = s == 0xfffeu ? e->v_raw_off[vv] : 0u;
    uint32_t v = 0u;
    while (v < nview && (view[v].s != s || view[v].uw != uw || view[v].off != off)) v++;
    if (v == nview) {
      if (nview == 32u) { dxFail(e, "too many views for the image fences"); break; }
      view[nview].s = s; view[nview].uw = uw; view[nview].off = off; nview++;
    }
    bit[i] = (uint8_t)((v + 1u) | (wr ? 64u : 0u));
  }
  int any = 0;
  for (int more = 1; more;) {
    more = 0;
    for (uint32_t b = 0; b < fn->nblock; b++) out[b] = 0u;
    for (int moved = 1; moved;) {   // what is written and not yet fenced at the end of each block; a union over the blocks that lead here
      moved = 0;
      for (uint32_t b = 0; b < fn->nblock; b++) {
        uint32_t w = 0u;
        for (uint32_t p = 0; p < fn->nblock; p++)
          for (uint32_t k = 0; k < fn->blocks[p].nsucc; k++) if ((uint32_t)fn->blocks[p].succ[k] == b) w |= out[p];
        for (uint32_t k = 0; k < fn->blocks[b].ninst; k++) {
          const uint32_t id = fn->blocks[b].insts[k];
          if (!bit[id]) continue;
          const uint32_t v = (bit[id] & 63u) - 1u;
          if (bit[id] & 64u) w |= 1u << v;
          else if (mark[id]) w = 0u;
          else if (w >> v & 1u) { mark[id] = 1u; more = any = 1; w = 0u; }
        }
        if (w & ~out[b]) { out[b] |= w; moved = 1; }
      }
    }
  }
  free(bit);
  free(out);
  if (any) e->tex_fence = mark; else free(mark);
  return 1;
}

int gpuc2EmitDxilEx(const V2Func *fn, const BindPlan *bp, const VariantProof *vp,
                    gpuReflect *reflect_out,
                    uint8_t **out_mlib, size_t *out_mlib_len,
                    DxilAbi *abi_out, char why[160]) {
  if (out_mlib) *out_mlib = NULL;
  if (out_mlib_len) *out_mlib_len = 0;
  if (abi_out) memset(abi_out, 0, sizeof *abi_out);
  if (why) why[0] = '\0';
  if (!fn || !bp || !fn->c || !fn->c->p || fn->nblock == 0u || fn->nrpo == 0u) {
    if (why) snprintf(why, 160, "null/empty fn");
    return GPU2_FALLBACK;
  }
  if (!mscAvailable()) { if (why) snprintf(why, 160, "msc unavailable"); return GPU2_FALLBACK; }
  const gpuProgram *p = fn->c->p;
  int mesh = p->stage == GPU_MESH;
  int vertex = p->stage == GPU_VERTEX;
  if (p->stage != GPU_COMPUTE && p->stage != GPU_PIXEL && !mesh && !vertex) {
    if (why) snprintf(why, 160, "unsupported stage");
    return GPU2_FALLBACK;
  }
  int is_pixel = (p->stage == GPU_PIXEL);
  t_dx_lean = dxLeanFor(p);
  if (gpuc2DxilFuncTap) gpuc2DxilFuncTap(fn);
  uint32_t threads = p->group[0] * p->group[1] * p->group[2];
  if (vertex && (p->flags & (GPU_F_RECT | GPU_F_UNLINKED) || !fn->c->compactAttrs ||
                 p->nattr > 32 || fn->uses_lds || fn->uses_barriers || fn->c->memWritten ||
                 (p->clip_control & ~0x1df00ffu))) {
    if (why) snprintf(why, 160, "vertex layout or side effects");
    return GPU2_FALLBACK;
  }
  if (mesh && !dxMeshEligible(fn, threads)) {
    if (why) snprintf(why, 160, "mesh output or memory effects");
    return GPU2_FALLBACK;
  }
  // LEAN_ONE_LANE: every thread is one console lane that asks only itself, as if the wave had no other lanes: any(m) is m, the first lane's value is its own.
  // Right where the program uses the first lane's value only for what is the same in all lanes, or to go through different resources one after the other; that is not proven here.
  __attribute__((cleanup(dxFreeKeep))) uint8_t *one_keep = !is_pixel && !vertex && (dxLean() & LEAN_ONE_LANE) ? dxOneLane(fn, 0) : NULL;
  if (!one_keep && p->stage == GPU_COMPUTE && (dxLean() & LEAN_ALONE)) one_keep = dxProvenLane(fn, threads);
  // GPU_F_ALONE (mesh): the same form, but only as far as v2Alone (alone2.c) proves that no lane can tell the difference; one_keep then holds the questions that still go to the wave. Not proven: the usual form, unchanged.
  if (mesh && (p->flags & GPU_F_ALONE) && !one_keep) {
    V2Alone told;
    one_keep = (uint8_t *)calloc(fn->ninst + 1u, 1u);
    const int alone = one_keep && v2Alone((V2Func *)fn, one_keep, &told);
    if (one_keep && getenv("XNATIVE_ALONE_TELL")) fprintf(stderr, "[ALONE] new %d any %u ask %u first %u ask %u why %s\n", alone, told.any, told.any_ask, told.first, told.first_ask, told.no ? told.no : "-");
    if (alone) t_dx_lean |= LEAN_ONE_LANE | LEAN_RANGE | LEAN_HANDLE | LEAN_BAND | LEAN_STRAIGHT | (told.quads ? LEAN_QUAD_MESH : 0u);
    else { free(one_keep); one_keep = NULL; }
  }
  if (is_pixel && (dxLean() & LEAN_OWN_PIXEL) && !one_keep) {
    V2Alone told;
    one_keep = (uint8_t *)calloc(fn->ninst + 1u, 1u);
    const int alone = one_keep && v2Alone((V2Func *)fn, one_keep, &told);
    if (one_keep && getenv("XNATIVE_ALONE_TELL")) fprintf(stderr, "[ALONE] pixel %d any %u ask %u first %u ask %u why %s\n", alone, told.any, told.any_ask, told.first, told.first_ask, told.no ? told.no : "-");
    if (!alone) { free(one_keep); one_keep = NULL; }
  }
  const int one_lane = one_keep != NULL;
  // Every thread a console lane of its own: stretches that only sort one small number are read from a table, and joins where that number has decided already are led past (dxil_table.h).
  __attribute__((cleanup(dxTablesFree))) DxTables *tables = one_lane && p->stage == GPU_COMPUTE && (dxLean() & LEAN_ALONE) ? dxTables(fn, one_keep) : NULL;
  const V2Func *const asked = fn;   // the program as it is: how a texture's or buffer's numbers are read is guessed from who reads them, and the copy has other readers
  if (tables) { fn = &tables->fn; uint8_t *k = one_keep; one_keep = tables->keep; tables->keep = k; }   // the copy has more instructions, and its own list of questions
  int paired = !one_lane && !is_pixel && fn->c->tg64 && threads >= 64u;
  // 64 threads, every one a console lane, instead of 32 with two lanes each: only where at least half of the questions to the wave are shown to be the lane's own (dxOwnAsks), as each that is left waits for all 64.
  __attribute__((cleanup(dxFreeKeep))) uint8_t *own = paired && p->stage == GPU_COMPUTE && threads == 64u && (dxLean() & LEAN_ALONE) ? dxOwnForm(fn) : NULL;
  if (own) paired = 0;
  // A thread that is one console lane already (waves of 32): each question to the wave that dxOwnAsks shows to be the lane's own is answered by the lane. No barrier is at stake, so one such question is enough.
  if (!own && !paired && !one_lane && p->stage == GPU_COMPUTE && (dxLean() & LEAN_OWN)) {
    own = (uint8_t *)calloc(fn->ninst + 1u, 1u);
    if (own && !dxOwnAsks(fn, own)) { free(own); own = NULL; }
  }
  __attribute__((cleanup(dxOnceFree))) DxOnce *once = NULL;   // LEAN_ONCE
  // Use independent Wave64 scratch for forward-only varying shaders.
  // A backedge requires the paired schedule, which never synchronizes
  // inside guest control flow. Keep the verified position-only schedule.
  if (mesh && paired && (p->clip_control || fn->c->extraAttrMask || fn->c->extraAttrLMask || fn->c->extraAttrHMask)) {
    uint8_t *seen = calloc(fn->nblock, 1);
    if (!seen) { if (why) snprintf(why, 160, "oom mesh backedge scan"); return GPU2_FALLBACK; }
    paired = 0;
    for (uint32_t i = 0; i < fn->nrpo; i++) {
      const V2Block *bk = &fn->blocks[fn->rpo[i]];
      seen[fn->rpo[i]] = 1;
      for (unsigned j = 0; j < bk->nsucc; j++)
        if (seen[bk->succ[j]]) paired = 1;
    }
    free(seen);
  }
  if (paired) {
    unsigned live = dxPairPeak(fn);

    // Keep the original multi-wave budget. For one wave, account for
    // synchronization removed by executing both halves in one SIMD group.
    // 205 is an estimate without a known reason; the shaders of xn_lean_geometry.h were measured above it.
    if (live > (mesh ? (p->flags & GPU_F_LEAN_GEOMETRY ? 255u : 205u) : (128u - 16u) / 2u)) {
      if (threads > 64u) {
        if (why) snprintf(why, 160, "paired live cap %u",live);
        return GPU2_FALLBACK;
      }
      paired = !mesh && threads == 64u && dxPairExchangeHeavy(fn, live);
    }
  }
  if (is_pixel) {
    if (p->flags & GPU_F_ORDERED) { if (why) snprintf(why, 160, "ps-ordered"); return GPU2_FALLBACK; }
    if (fn->uses_lds) { if (why) snprintf(why, 160, "ps-lds"); return GPU2_FALLBACK; }
  } else if (!vertex) {
    if (fn->wave64 && (fn->c->needDual || fn->c->dual)) {
      if (why) snprintf(why, 160, "wave64-dual");
      return GPU2_FALLBACK;
    }
    if (fn->c->tg64) {
      // Single-group exchanges use scratch. For multiple waves only
      // original convergent guest barriers may rendezvous the group.
      if (!fn->wave64 || !threads || threads % 64u || threads > 1024u) {
        if (why) snprintf(why, 160, "tg64 group shape (wave64 %d, %u threads)", fn->wave64 ? 1 : 0, threads);
        return GPU2_FALLBACK;
      }
      for (uint32_t i = 0; i < fn->ninst; i++) {
        const V2Inst *in = &fn->insts[i];
        if (in->flags & V2_F_DEAD) continue;
        if (in->kind == V2_OP_BRANCH || in->kind == V2_OP_READLANE) {
          unsigned arg = in->kind == V2_OP_READLANE ? 1u : 0u;
          if (in->nargs <= arg) { if (why) snprintf(why, 160, "tg64 malformed branch/readlane"); return GPU2_FALLBACK; }
          V2Val v = fn->args[in->arg_off + arg];
          if (v >= fn->nval || fn->def_inst[v] >= fn->ninst ||
              fn->insts[fn->def_inst[v]].uni < V2_UNI_WAVE) {
            if (why) snprintf(why, 160, "tg64 nonuniform branch or lane");
            return GPU2_FALLBACK;
          }
        }
        if ((in->kind == V2_OP_LDS_OP && in->aux1 == 2u) ||
            (in->kind == V2_OP_ANY && in->aux0) ||
            (in->kind == V2_OP_BALLOT && in->type != V2_T_U64) ||
            (in->kind == V2_OP_MASK_BIT && in->nargs != 2u)) {
          if (why) snprintf(why, 160, "tg64 unsupported op %u/%u", (unsigned)in->kind, in->aux0);
          return GPU2_FALLBACK;
        }
      }
    } else if (fn->wave64) {
      for (uint32_t i = 0; i < fn->ninst; i++) {
        const V2Inst *in = &fn->insts[i];
        if (in->flags & V2_F_DEAD) continue;
        if (in->kind == V2_OP_BALLOT || in->kind == V2_OP_READLANE || in->kind == V2_OP_WRITELANE ||
            in->kind == V2_OP_PIXEL_REDUCE || (in->kind == V2_OP_BARRIER && (in->aux0 & 0x100u)) ||
            (in->kind == V2_OP_LDS_OP && in->aux1 == 2u)) {
          if (why) snprintf(why, 160, "wave64-cross-half");
          return GPU2_NEED_DUAL;
        }
      }
    }
    // Uniform loop decisions imply the same dynamic barrier sequence for
    // every wave in the group, independent of the guest wave width.
    if (!mesh && !fn->c->tg64 && fn->uses_barriers && computeNeedsRounds(fn->c) && !dxBarriersConverge(fn) &&
        !dxGroupLoops(fn)) {
      if (why) snprintf(why, 160, "barrier-rounds");
      return GPU2_FALLBACK;
    }
  }
  // BVH4 intersection (V2_OP_BVH_INTERSECT) lowered directly via guest band rawBufferLoad + box16/box32/tri math.

  unsigned gx = p->group[0] ? p->group[0] : 1u;
  unsigned gy = p->group[1] ? p->group[1] : 1u;
  unsigned gz = p->group[2] ? p->group[2] : 1u;
  unsigned flat_n = is_pixel ? 1u : (gx * gy * gz);

  if (paired) flat_n /= 2u;
  DxHalf high = {0};
  DxilAbi local_abi;
  memset(&local_abi, 0, sizeof local_abi);
  local_abi.user_cb_slot = UINT32_MAX;
  local_abi.gx = flat_n; local_abi.gy = 1u; local_abi.gz = 1u;

  DxEmit e;
  memset(&e, 0, sizeof e);
  e.fn = fn;
  e.bp = bp;
  e.vp = vp;
  e.abi = &local_abi;
  e.is_pixel = is_pixel;
  for (unsigned k = 0; k < 7u; k++) e.ps_pl_base[k] = DX_VAL_NONE;
  for (unsigned a = 0; a < 32u; a++) for (unsigned k = 0; k < 4u; k++) e.ps_plane[a][k][0] = DX_VAL_NONE;
  e.ps_pos_sig = e.ps_front_sig = e.ps_bary_sig = e.ps_depth_sig = e.ps_stencil_sig = e.ps_cov_sig = UINT32_MAX;
  e.ps_depth_slot = e.ps_stencil_slot = e.ps_cov_slot = e.ps_valid_slot = DX_VAL_NONE;
  for (unsigned a = 0; a < 32u; a++) {
    e.ps_attr_z_sig[a] = UINT32_MAX;
    for (unsigned h = 0; h < 3u; h++) e.ps_attr_sig[a][h] = UINT32_MAX;
  }
  for (unsigned k = 0; k < 8u; k++) {
    e.ps_rt_sig[k] = UINT32_MAX;
    for (unsigned ch = 0; ch < 4u; ch++) e.ps_rt_slot[k][ch] = DX_VAL_NONE;
  }
  e.m = vertex ? dxilModCreateVertex() : mesh ? dxilModCreateMesh(flat_n, p->mesh_vertices, p->mesh_primitives, p->mesh_topology) :
        is_pixel ? dxilModCreatePixel((p->flags & GPU_F_EARLY_Z) != 0u) : dxilModCreate(flat_n, 1u, 1u, 32u);
  if (!e.m) { if (why) snprintf(why, 160, "oom dxilMod"); return GPU2_FALLBACK; }
  {
    uint32_t r69_off = shaderGpucR69OffMask();
    e.native_f16 = (r69_off & V2_R69_NATIVE_F16) ? 0 : 1;
    e.fp_fmf     = (!(r69_off & V2_R69_DXIL_FMF) && fn->c->fastMath) ? DX_FMF_SAFE_FAST : 0u;
    e.exact_rcp  = p->stage == GPU_COMPUTE && (p->forms & SHADER_FORM_RCP) != 0u;
    dxilSetCseFlags(e.m, (e.native_f16 ? DXIL_CSE_PACK16 : 0u) | (e.fp_fmf ? DXIL_CSE_FMF_FOLD : 0u));
  }
  if (is_pixel || mesh || vertex) e.uses_global_heap = 1;
  for (uint32_t i = 0; i < DXIL_MAX_RES_HEAP; i++) { e.res_handle[i] = DX_VAL_NONE; e.res_handle_bb[i] = UINT32_MAX; e.buf_size_v[i] = DX_VAL_NONE; }
  e.lean_hi4[0] = e.lean_hi4[1] = e.lean_span = DX_VAL_NONE;
  for (uint32_t i = 0; i < DXIL_MAX_SAMP_HEAP; i++) e.samp_handle[i] = DX_VAL_NONE;
  e.user_cb_handle = DX_VAL_NONE;
  e.static_res_base = e.static_samp_base = DX_VAL_NONE;
  e.view_rows_v = e.samp_rows_v = DX_VAL_NONE;
  e.addr_hi0_v = e.addr_hi1_v = e.samp_lo_v = e.dummy_base_v = DX_VAL_NONE;
  e.band_base_v = e.has_samp_v = e.hi0_sh_v = e.hi1_sh_v = DX_VAL_NONE;
  e.band_cache_bb = UINT32_MAX;
  e.views_meta_h = e.uav_dirty_h = DX_VAL_NONE;
  e.gid[0] = e.gid[1] = e.gid[2] = DX_VAL_NONE;
  e.group_list[0] = e.group_list[1] = e.group_list[2] = DX_VAL_NONE;
  e.tid[0] = e.tid[1] = e.tid[2] = DX_VAL_NONE;
  e.flat_tid = DX_VAL_NONE;

  e.blk_entry   = (uint32_t *)malloc(fn->nblock * sizeof(uint32_t));
  e.blk_exit    = (uint32_t *)malloc(fn->nblock * sizeof(uint32_t));
  e.vmap        = (DxVal *)malloc((fn->nval + 1u) * sizeof(DxVal));
  e.v_bp_slot   = (uint32_t *)malloc((fn->nval + 1u) * sizeof(uint32_t));
  e.v_raw_uw    = (uint16_t *)malloc((fn->nval + 1u) * sizeof(uint16_t));
  e.v_raw_off   = (uint32_t *)calloc(fn->nval + 1u, sizeof(uint32_t));
  e.v_phi_inst  = (uint32_t *)malloc((fn->nval + 1u) * sizeof(uint32_t));
  e.v_is_csamp  = (uint8_t *)calloc(fn->nval + 1u, 1u);
  e.mres_idx    = (int32_t *)malloc((fn->nval + 1u) * sizeof(int32_t));
  e.inst_bp_slot= (uint32_t *)malloc((fn->ninst + 1u) * sizeof(uint32_t));
  e.inst_raw_uw = (uint16_t *)malloc((fn->ninst + 1u) * sizeof(uint16_t));
  e.inst_raw_off= (uint32_t *)calloc(fn->ninst + 1u, sizeof(uint32_t));
  e.inst_carry  = (DxVal *)malloc((fn->ninst + 1u) * sizeof(DxVal));
  e.v_is_rodata_wb = (uint8_t *)calloc(fn->nval + 1u, 1u);
  e.slot_comp_cls = (uint8_t *)calloc(bp->nslots ? bp->nslots : 1u, 1u);
  e.slot_agree = (uint8_t *)calloc(bp->nslots ? bp->nslots : 1u, 1u);
  e.inst_agree = (uint8_t *)calloc(fn->ninst ? fn->ninst : 1u, 1u);
  e.inst_comp_cls = (uint8_t *)calloc(fn->ninst + 1u, 1u);
  e.v_wb_lo     = (DxVal *)malloc((fn->nval + 1u) * sizeof(DxVal));
  e.v_wb_hi     = (DxVal *)malloc((fn->nval + 1u) * sizeof(DxVal));
  e.v_cb_vd     = (DxVal (*)[4])malloc((fn->nval + 1u) * sizeof(*e.v_cb_vd));
  e.v_view_cls  = (DxVal *)malloc((fn->nval + 1u) * sizeof(DxVal));
  e.bp_uav_buf  = (uint8_t *)calloc(bp->nslots ? bp->nslots : 1u, 1u);
  uint8_t *skip_inst = (uint8_t *)calloc(fn->ninst + 1u, 1u);
  if (!e.blk_entry || !e.blk_exit || !e.vmap || !e.v_bp_slot || !e.v_raw_uw || !e.v_raw_off || !e.v_phi_inst || !e.v_is_csamp || !e.mres_idx || !e.inst_bp_slot || !e.inst_raw_uw || !e.inst_raw_off || !e.inst_carry || !e.v_is_rodata_wb || !e.slot_comp_cls || !e.slot_agree || !e.inst_agree || !e.inst_comp_cls || !e.v_wb_lo || !e.v_wb_hi || !e.v_cb_vd || !e.v_view_cls || !e.bp_uav_buf || !skip_inst) {
    dxFail(&e, "oom tables");
    goto cleanup;
  }
  for (uint32_t i = 0; i < fn->nval; i++) {
    e.vmap[i] = DX_VAL_NONE; e.v_bp_slot[i] = UINT32_MAX; e.v_raw_uw[i] = 0xffffu;
    e.v_phi_inst[i] = UINT32_MAX; e.mres_idx[i] = -1;
    e.v_wb_lo[i] = e.v_wb_hi[i] = e.v_view_cls[i] = DX_VAL_NONE;
    e.v_cb_vd[i][0] = e.v_cb_vd[i][1] = e.v_cb_vd[i][2] = e.v_cb_vd[i][3] = DX_VAL_NONE;
  }
  for (uint32_t i = 0; i < fn->ninst; i++) { e.inst_bp_slot[i] = UINT32_MAX; e.inst_raw_uw[i] = 0xffffu; e.inst_carry[i] = DX_VAL_NONE; }

  // 1. Map BindPlan static slots -> V2Inst & V2Val
  for (uint32_t u = 0; u < bp->nuses; u++) {
    const BindUse *bu = &bp->uses[u];
    if (bu->slot != UINT32_MAX && bu->effect_id < fn->ninst) {
      e.inst_bp_slot[bu->effect_id] = bu->slot;
      V2Val dst = fn->insts[bu->effect_id].dst;
      if (dst < fn->nval) e.v_bp_slot[dst] = bu->slot;
    }
  }
  // Resolve const samplers, static-SMEM descriptor chains (incl. PHI cycles), & uniform-PHI descriptor joins
  for (uint32_t i = 0; i < fn->ninst; i++) {
    const V2Inst *in = &fn->insts[i];
    if (in->flags & V2_F_DEAD) continue;
    if (in->kind == V2_OP_RESOLVE_SAMP && in->dst < fn->nval && e.v_bp_slot[in->dst] == UINT32_MAX && in->nargs >= 4u) {
      uint32_t dummy;
      int all_const = 1;
      for (uint32_t k = 0; k < 4u; k++) if (!dxTryConstU32(&e, fn->args[in->arg_off + k], &dummy)) { all_const = 0; break; }
      if (all_const) {
        e.v_bp_slot[in->dst] = 0u; // sentinel; words read directly from def_inst
        e.v_is_csamp[in->dst] = 1u;
      }
    }
    if ((in->kind == V2_OP_LOAD_CB || in->kind == V2_OP_LOAD_BD) &&
        in->dst < fn->nval && e.v_bp_slot[in->dst] == UINT32_MAX && in->nargs >= 1u) {
      uint16_t uw = 0xffffu; uint32_t boff = 0u;
      uint16_t wcls = (in->kind == V2_OP_LOAD_CB) ? BIND_OP_CB : BIND_OP_BUFFER;
      uint32_t s = dxFindBpSlotOrRawForSmem(&e, fn->args[in->arg_off], wcls, &uw, &boff);
      if (s != UINT32_MAX) {
        e.v_bp_slot[in->dst] = s;
        e.inst_bp_slot[i] = s;
        if (s == 0xfffeu) { e.v_raw_uw[in->dst] = uw; e.v_raw_off[in->dst] = boff; e.inst_raw_uw[i] = uw; e.inst_raw_off[i] = boff; }
      }
    }
    if (in->kind == V2_OP_RESOLVE_VIEW && in->dst < fn->nval && e.v_bp_slot[in->dst] == UINT32_MAX && in->nargs >= 1u) {
      V2Val a0 = fn->args[in->arg_off];
      uint16_t uw = 0xffffu; uint32_t boff = 0u;
      uint32_t s = dxFindBpSlotOrRawForSmem(&e, a0, BIND_OP_VIEW, &uw, &boff);
      if (s != UINT32_MAX) {
        e.v_bp_slot[in->dst] = s;
        e.inst_bp_slot[i] = s;
        if (s == 0xfffeu) { e.v_raw_uw[in->dst] = uw; e.v_raw_off[in->dst] = boff; e.inst_raw_uw[i] = uw; e.inst_raw_off[i] = boff; }
      } else if (a0 < fn->nval && fn->def_inst[a0] < fn->ninst && fn->insts[fn->def_inst[a0]].kind == V2_OP_PHI) {
        uint32_t piid = fn->def_inst[a0];
        const V2Inst *ph = &fn->insts[piid];
        int all_ok = (ph->nargs > 0u);
        for (uint32_t k = 0; k < ph->nargs; k++) {
          uint16_t kuw = 0xffffu; uint32_t kboff = 0u;
          uint32_t sk = dxFindBpSlotOrRawForSmem(&e, fn->args[ph->arg_off + k], BIND_OP_VIEW, &kuw, &kboff);
          if (sk == UINT32_MAX) { all_ok = 0; break; }
        }
        if (all_ok) {
          e.v_bp_slot[in->dst] = 0xfffffffeu;
          e.v_phi_inst[in->dst] = piid;
        }
      }
    }
    if ((in->kind == V2_OP_BUF_LOAD || in->kind == V2_OP_BUF_STORE || in->kind == V2_OP_BUF_ATOMIC) &&
        e.inst_bp_slot[i] == UINT32_MAX && in->nargs >= 4u) {
      uint16_t uw = 0xffffu; uint32_t boff = 0u;
      uint32_t s = dxFindBpSlotOrRawForSmem(&e, fn->args[in->arg_off], BIND_OP_BUFFER, &uw, &boff);
      if (s != UINT32_MAX) {
        e.inst_bp_slot[i] = s;
        if (s == 0xfffeu) { e.inst_raw_uw[i] = uw; e.inst_raw_off[i] = boff; }
      } else {
        for (uint32_t u = 0; u < bp->nuses; u++) {
          if (bp->uses[u].effect_id == i && (bp->uses[u].flags & BIND_F_STATIC) && bp->uses[u].user_word != 0xffffu) {
            e.inst_bp_slot[i] = 0xfffeu;
            e.inst_raw_uw[i] = bp->uses[u].user_word;
            e.inst_raw_off[i] = bp->uses[u].first_byte;
            break;
          }
        }
      }
    }
  }

  // Mark pure descriptor-chain instructions to skip + O(N) BFS mark-live from roots (prunes dead descriptor PHI cycles!)
  {
    uint8_t *desc_skip = (uint8_t *)calloc(fn->ninst + 1u, 1u);
    uint8_t *live_inst = (uint8_t *)calloc(fn->ninst + 1u, 1u);
    uint32_t *work     = (uint32_t *)malloc((fn->ninst + 1u) * sizeof(uint32_t));
    if (!desc_skip || !live_inst || !work) { free(desc_skip); free(live_inst); free(work); dxFail(&e, "oom liveness"); goto cleanup; }
    for (uint32_t i = 0; i < fn->ninst; i++) {
      const V2Inst *in = &fn->insts[i];
      if (in->flags & V2_F_DEAD) { desc_skip[i] = 1u; continue; }
      if ((in->kind == V2_OP_LOAD_CB || in->kind == V2_OP_RESOLVE_VIEW || in->kind == V2_OP_RESOLVE_SAMP || in->kind == V2_OP_LOAD_BD) &&
          in->dst < fn->nval && e.v_bp_slot[in->dst] != UINT32_MAX) {
        desc_skip[i] = 1u;
      }
    }
    uint32_t qh = 0u, qt = 0u;
    for (uint32_t i = 0; i < fn->ninst; i++) {
      if (desc_skip[i]) continue;
      const V2Inst *in = &fn->insts[i];
      if ((in->flags & V2_F_SIDE_FX) ||
          in->kind == V2_OP_JUMP || in->kind == V2_OP_BRANCH || in->kind == V2_OP_END ||
          in->kind == V2_OP_EXPORT || in->kind == V2_OP_KILL ||
          in->kind == V2_OP_BARRIER || in->kind == V2_OP_FENCE ||
          in->kind == V2_OP_BD_STORE || in->kind == V2_OP_BUF_STORE || in->kind == V2_OP_BUF_ATOMIC ||
          in->kind == V2_OP_GLOBAL_STORE || in->kind == V2_OP_GLOBAL_ATOMIC) {
        live_inst[i] = 1u;
        work[qt++] = i;
      }
    }
    while (qh < qt) {
      uint32_t i = work[qh++];
      const V2Inst *in = &fn->insts[i];
      uint32_t a0 = 0u;
      if ((in->kind == V2_OP_BUF_LOAD || in->kind == V2_OP_BUF_STORE || in->kind == V2_OP_BUF_ATOMIC) &&
          e.inst_bp_slot[i] != UINT32_MAX && fn->c->op[in->aux0].i.row->enc != E_MTBUF) {
        a0 = 4u;
      } else if (in->kind == V2_OP_CB_LOAD || in->kind == V2_OP_BD_LOAD || in->kind == V2_OP_BD_STORE) {
        V2Val hv = in->nargs ? fn->args[in->arg_off] : V2_VAL_NONE;
        if (hv < fn->nval && e.v_bp_slot[hv] != UINT32_MAX) a0 = 1u;
      } else if (in->kind == V2_OP_IMG_OP) {
        int has_samp = (in->aux1 & 0x100u) != 0u;
        V2Val vv = in->nargs ? fn->args[in->arg_off] : V2_VAL_NONE;
        if (vv < fn->nval && e.v_bp_slot[vv] != UINT32_MAX) {
          a0 = 1u;
          if (has_samp && in->nargs >= 2u) {
            V2Val sv = fn->args[in->arg_off + 1u];
            if (sv < fn->nval && e.v_bp_slot[sv] != UINT32_MAX) a0 = 2u;
          }
        }
      }
      for (uint32_t a = a0; a < in->nargs; a++) {
        V2Val av = fn->args[in->arg_off + a];
        if (av >= fn->nval) continue;
        uint32_t di = fn->def_inst[av];
        if (di < fn->ninst && !desc_skip[di] && !live_inst[di]) {
          live_inst[di] = 1u;
          work[qt++] = di;
        }
      }
    }
    for (uint32_t i = 0; i < fn->ninst; i++) skip_inst[i] = live_inst[i] ? 0u : 1u;
    free(desc_skip);
    free(live_inst);
    free(work);
  }

  // Wave B: Detect live dynamic memory / bindless instructions & promote live unresolved descriptors to DX_SLOT_DYN
  for (uint32_t i = 0; i < fn->ninst; i++) {
    if (skip_inst[i]) continue;
    const V2Inst *in = &fn->insts[i];
    const V2Val *av = fn->args + in->arg_off;
    switch (in->kind) {
      case V2_OP_SMEM_LOAD:
        if ((in->aux0 & 0x100u) || in->nargs < 2u || !dxIsRodataHi(fn, av[1], 0)) e.uses_global_heap = 1;
        break;
      case V2_OP_LOAD_WB:
        if (in->nargs < 2u || !dxIsRodataHi(fn, av[1], 0)) e.uses_global_heap = 1;
        break;
      case V2_OP_GLOBAL_LOAD:
        if (in->nargs < 1u || !dxGlobalAddrIsRodata(fn, av[0])) e.uses_global_heap = 1;
        break;
      case V2_OP_GLOBAL_STORE:
        e.uses_global_heap = 1;
        e.uses_global_write = 1;
        break;
      case V2_OP_GLOBAL_ATOMIC:
        e.uses_global_heap = 1;
        e.uses_global_write = 1;
        e.has_glob_atomic = 1;
        break;
      case V2_OP_BVH_INTERSECT:
        e.uses_global_heap = 1;
        break;
      case V2_OP_LOAD_CB:
      case V2_OP_LOAD_BD:
      case V2_OP_RESOLVE_VIEW:
      case V2_OP_RESOLVE_SAMP:
        if (in->dst < fn->nval && e.v_bp_slot[in->dst] == UINT32_MAX) {
          e.v_bp_slot[in->dst] = DX_SLOT_DYN;
          e.uses_global_heap = 1;
          if (in->kind == V2_OP_RESOLVE_VIEW) e.uses_global_tex_read = 1;
          if (in->kind == V2_OP_RESOLVE_SAMP) e.has_dyn_samp = 1;
        }
        break;
      case V2_OP_BUF_LOAD:
        if (e.inst_bp_slot[i] == UINT32_MAX || fn->c->op[in->aux0].i.row->enc == E_MTBUF)
          e.uses_global_heap = 1;
        break;
      case V2_OP_BUF_STORE:
      case V2_OP_BUF_ATOMIC:
        if (e.inst_bp_slot[i] == UINT32_MAX || e.inst_bp_slot[i] == DX_SLOT_DYN ||
            fn->c->op[in->aux0].i.row->enc == E_MTBUF) {
          e.uses_global_heap = 1;
          e.uses_global_write = 1;
        }
        break;
      default: break;
    }
  }
  // Opt-in A/B exclusions use the existing MSL path, including its native BindPlan.
  // Only inspect live operations after resource resolution. Unknown modes leave MSC enabled.
  const char *exclude = (is_pixel || mesh || vertex) ? NULL : getenv("XNATIVE_MSC_EXCLUDE");
  if (exclude && *exclude) {
    int skip = (!strcmp(exclude, "global") && e.uses_global_heap) ||
               (!strcmp(exclude, "wave64") && fn->c->wave64) ||
               (!strcmp(exclude, "sampler") && e.has_dyn_samp);
    int view = !strcmp(exclude, "view"), sample = !strcmp(exclude, "sample");
    for (uint32_t i = 0; (view || sample) && !skip && i < fn->ninst; ++i) {
      const V2Inst *in = &fn->insts[i];
      if (skip_inst[i] || (in->flags & V2_F_DEAD) || in->kind != V2_OP_IMG_OP || !in->nargs) continue;
      V2Val v = fn->args[in->arg_off];
      if (v < fn->nval && e.v_bp_slot[v] == DX_SLOT_DYN &&
          (view || !strncmp(fn->c->op[in->aux0].i.row->name, "image_sample", 12))) skip = 1;
    }
    if (skip) { dxFail(&e, "MSC excluded by XNATIVE_MSC_EXCLUDE"); goto cleanup; }
  }
  if (e.uses_global_heap) {
    dxilEnableRootCb0(e.m, 4096u);
    local_abi.flags |= DXIL_ABI_F_GLOBAL_HEAP;
  }
  if (e.has_dyn_samp) dxilAddSfi0(e.m, DX_SFI_SAMP_HEAP_INDEXING);

  // Record which raw buffers are written/atomically accessed so loads share the UAV handle & stay coherent.
  for (uint32_t i = 0; i < fn->ninst; i++) {
    if (skip_inst[i]) continue;
    const V2Inst *in = &fn->insts[i];
    if (in->kind == V2_OP_BD_STORE && in->nargs >= 1u) {
      V2Val hv = fn->args[in->arg_off];
      if (hv < fn->nval) {
        uint32_t s = e.v_bp_slot[hv];
        if (s == DX_SLOT_DYN || s == UINT32_MAX) { e.uses_global_write = 1; }
        dxMarkBufUav(&e, s, (s == 0xfffeu) ? e.v_raw_uw[hv] : 0xffffu, (s == 0xfffeu) ? e.v_raw_off[hv] : 0u, 1u);
      }
    } else if (in->kind == V2_OP_BUF_STORE || in->kind == V2_OP_BUF_ATOMIC) {
      uint32_t s = e.inst_bp_slot[i];
      uint16_t uw = (s == 0xfffeu) ? e.inst_raw_uw[i] : 0xffffu;
      uint32_t off = (s == 0xfffeu) ? e.inst_raw_off[i] : 0u;
      dxMarkBufUav(&e, s, uw, off, (in->kind == V2_OP_BUF_ATOMIC) ? 3u : 1u);
    }
  }

  // Detect inter-thread sync ops (barriers/atomics) and live image/buffer aliasing.
  // Scopes s_barrier UAV fences and V2_OP_FENCE strictly to proven device/texture hazards.
  {
    struct { uint32_t s; uint16_t uw; uint32_t off; uint8_t side; } st_v[64];
    uint32_t n_st_v = 0u;
    int has_any_st = 0, has_dyn_st = 0, has_lds_atomic = 0;
    int saw_real_bar = 0;
    for (uint32_t bi = 0; bi < fn->nblock; bi++) {
      const V2Block *vb = &fn->blocks[fn->rpo[bi]];
      for (uint32_t ii = 0; ii < vb->ninst; ii++) {
        uint32_t i = vb->insts[ii];
        if (skip_inst[i]) continue;
        const V2Inst *in = &fn->insts[i];
        if (in->kind == V2_OP_BARRIER) {
          if (!(in->aux0 & 0x100u)) {
            e.has_sync_ops = 1;
            e.has_real_bar = 1;
            saw_real_bar = 1;
          }
        } else if (in->kind == V2_OP_BUF_ATOMIC || in->kind == V2_OP_GLOBAL_ATOMIC) {
          e.has_sync_ops = 1;
          e.has_dev_wr = 1;
          e.has_coh_mem = 1;
        } else if (in->kind == V2_OP_BUF_STORE || in->kind == V2_OP_BD_STORE || in->kind == V2_OP_GLOBAL_STORE) {
          e.has_dev_wr = 1;
          if (in->flags & V2_F_COHERENT) e.has_coh_mem = 1;
        } else if (in->kind == V2_OP_BUF_LOAD || in->kind == V2_OP_BD_LOAD || in->kind == V2_OP_GLOBAL_LOAD ||
                   in->kind == V2_OP_BVH_INTERSECT || in->kind == V2_OP_CB_LOAD) {
          if (in->kind == V2_OP_GLOBAL_LOAD || in->kind == V2_OP_BVH_INTERSECT) {
            e.has_raw_rd = 1;
          } else if (in->kind == V2_OP_BUF_LOAD) {
            uint32_t bs = e.inst_bp_slot[i];
            uint16_t buw = (bs == 0xfffeu) ? e.inst_raw_uw[i] : 0xffffu;
            uint32_t boff = (bs == 0xfffeu) ? e.inst_raw_off[i] : 0u;
            if (bs == UINT32_MAX || bs == DX_SLOT_DYN || dxBufUavFlags(&e, bs, buw, boff) != 0u) e.has_raw_rd = 1;
          } else if (in->kind == V2_OP_BD_LOAD) {
            V2Val hv = (in->nargs >= 1u) ? fn->args[in->arg_off] : V2_VAL_NONE;
            uint32_t bs = (hv < fn->nval) ? e.v_bp_slot[hv] : UINT32_MAX;
            uint16_t buw = (bs == 0xfffeu) ? e.v_raw_uw[hv] : 0xffffu;
            uint32_t boff = (bs == 0xfffeu) ? e.v_raw_off[hv] : 0u;
            if (bs == UINT32_MAX || bs == DX_SLOT_DYN || dxBufUavFlags(&e, bs, buw, boff) != 0u) e.has_raw_rd = 1;
          }
          if (in->flags & V2_F_COHERENT) { e.has_sync_ops = 1; e.has_coh_mem = 1; }
        } else if (in->kind == V2_OP_SMEM_LOAD) {
          if (in->flags & V2_F_COHERENT) { e.has_sync_ops = 1; e.has_coh_mem = 1; }
        } else if (in->kind == V2_OP_LDS_OP && (in->aux1 & 3u) == 0u) {
          const char *lnm = fn->c->op[in->aux0].i.row->name;
          if (strncmp(lnm, "ds_read", 7) != 0 && strncmp(lnm, "ds_write", 8) != 0) has_lds_atomic = 1;
        }
        if (in->kind != V2_OP_IMG_OP || in->nargs < 1u) continue;
        const Inst *iinst = &fn->c->op[in->aux0].i;
        const char *inm = iinst->row->name;
        unsigned idim = instField(iinst, 3, 3);
        if (idim == 0u || idim == 4u) {
          local_abi.flags |= DXIL_ABI_F_HAS_1D_OP;
          if (strncmp(inm, "image_store", 11) == 0 || strncmp(inm, "image_atomic", 12) == 0)
            local_abi.flags |= DXIL_ABI_F_HAS_1D_UAV;
        }
        if (strncmp(inm, "image_atomic", 12) == 0) {
          e.has_sync_ops = 1;
          e.has_img_atomic = 1;
          e.has_tex_wr = 1;
          e.has_tex_rd = 1;
        } else if (strncmp(inm, "image_store", 11) == 0) {
          e.has_tex_wr = 1;
          if (instField(iinst, 13, 1) || instField(iinst, 7, 1)) e.has_coh_mem = 1;
        } else if (strncmp(inm, "image_load", 10) == 0 || strncmp(inm, "image_sample", 12) == 0 ||
                   strncmp(inm, "image_gather", 12) == 0) {
          e.has_tex_rd = 1;
          if (strncmp(inm, "image_load", 10) == 0 && (instField(iinst, 13, 1) || instField(iinst, 7, 1))) {
            e.has_sync_ops = 1;
            e.has_coh_mem = 1;
          }
        }
        if (strncmp(inm, "image_store", 11) != 0 && strncmp(inm, "image_atomic", 12) != 0) continue;
        has_any_st = 1;
        V2Val vv = fn->args[in->arg_off];
        uint32_t s = (vv < fn->nval) ? e.v_bp_slot[vv] : UINT32_MAX;
        if (s == UINT32_MAX || s == DX_SLOT_DYN) { e.uses_global_write = 1; }
        if (s == UINT32_MAX || s == DX_SLOT_DYN || s == 0xfffffffeu) { has_dyn_st = 1; e.has_tex_waw_bar = 1; continue; }
        uint16_t uw = (s == 0xfffeu) ? e.v_raw_uw[vv] : 0xffffu;
        uint32_t off = (s == 0xfffeu) ? e.v_raw_off[vv] : 0u;
        uint8_t side = saw_real_bar ? 2u : 1u;
        int found = 0;
        for (uint32_t j = 0; j < n_st_v; j++) {
          if (st_v[j].s == s && st_v[j].uw == uw && st_v[j].off == off) {
            st_v[j].side |= side;
            if (st_v[j].side == 3u) e.has_tex_waw_bar = 1;
            found = 1;
            break;
          }
        }
        if (!found) {
          if (n_st_v < 64u) { st_v[n_st_v].s = s; st_v[n_st_v].uw = uw; st_v[n_st_v].off = off; st_v[n_st_v].side = side; n_st_v++; }
          else { has_dyn_st = 1; e.has_tex_waw_bar = 1; }
        }
      }
    }
    if (e.has_real_bar && has_any_st && !e.has_tex_waw_bar && fn->nblock > 0u) {
      uint32_t *rpos = (uint32_t *)malloc((size_t)fn->nblock * sizeof *rpos);
      if (!rpos) {
        e.has_tex_waw_bar = 1;
      } else {
        for (uint32_t bi = 0; bi < fn->nblock; bi++) rpos[bi] = UINT32_MAX;
        for (uint32_t p = 0; p < fn->nblock; p++) rpos[fn->rpo[p]] = p;
        for (uint32_t bi = 0; bi < fn->nblock && !e.has_tex_waw_bar; bi++) {
          uint32_t lat_pos = rpos[bi];
          if (lat_pos == UINT32_MAX) continue;
          const V2Block *vb = &fn->blocks[bi];
          for (uint32_t si = 0; si < vb->nsucc && !e.has_tex_waw_bar; si++) {
            uint32_t sblk = vb->succ[si];
            if (sblk < fn->nblock && rpos[sblk] <= lat_pos) {
              uint32_t hdr_pos = rpos[sblk];
              int loop_bar = 0, loop_st = 0;
              for (uint32_t p = hdr_pos; p <= lat_pos && p < fn->nblock; p++) {
                const V2Block *lb = &fn->blocks[fn->rpo[p]];
                for (uint32_t k = 0; k < lb->ninst; k++) {
                  uint32_t id = lb->insts[k];
                  if (skip_inst[id]) continue;
                  const V2Inst *li = &fn->insts[id];
                  if (li->kind == V2_OP_BARRIER && !(li->aux0 & 0x100u)) loop_bar = 1;
                  if (li->kind == V2_OP_IMG_OP && strncmp(fn->c->op[li->aux0].i.row->name, "image_store", 11) == 0) loop_st = 1;
                }
              }
              if (loop_bar && loop_st) e.has_tex_waw_bar = 1;
            }
          }
        }
        free(rpos);
      }
    }
    if (has_any_st) {
      for (uint32_t i = 0; i < fn->ninst && !e.has_rw_tex_alias; i++) {
        if (skip_inst[i]) continue;
        const V2Inst *in = &fn->insts[i];
        if (in->kind != V2_OP_IMG_OP || in->nargs < 1u) continue;
        const char *inm = fn->c->op[in->aux0].i.row->name;
        if (strncmp(inm, "image_load", 10) != 0 && strncmp(inm, "image_sample", 12) != 0 &&
            strncmp(inm, "image_gather", 12) != 0) continue;
        V2Val vv = fn->args[in->arg_off];
        uint32_t s = (vv < fn->nval) ? e.v_bp_slot[vv] : UINT32_MAX;
        if (has_dyn_st || s == UINT32_MAX || s == DX_SLOT_DYN || s == 0xfffffffeu) { e.has_rw_tex_alias = 1; break; }
        uint16_t uw = (s == 0xfffeu) ? e.v_raw_uw[vv] : 0xffffu;
        uint32_t off = (s == 0xfffeu) ? e.v_raw_off[vv] : 0u;
        for (uint32_t j = 0; j < n_st_v; j++) {
          if (st_v[j].s == s && st_v[j].uw == uw && st_v[j].off == off) { e.has_rw_tex_alias = 1; break; }
        }
      }
    }
    if (has_lds_atomic && (fn->wave64 || flat_n > 32u) &&
        (e.has_dev_wr || e.has_tex_wr || e.has_img_atomic)) {
      e.has_sync_ops = 1;
    }
  }

  VariantProof own_vp;
  if (vp && vp->specialize == VARIANT_MSC_SLOT_CLASSES) {
    own_vp = *vp;
    e.vp = vp = &own_vp;
    if (own_vp.guess & V2_GUESS_KINDS) {
      e.fn = asked; dxInferAllSlotTypes(&e, skip_inst, NULL); e.fn = fn;   // counts the uses
      dxGuessKinds(&e, skip_inst, &own_vp);
    }
    dxDropSampledInts(&e, skip_inst, &own_vp);
  }
  if (fn->c->p->stage == GPU_COMPUTE && (fn->c->p->flags & GPU_F_TEX_FENCE) && !dxTexFences(&e, skip_inst)) dxFail(&e, "no memory for the image fences");
  e.fn = asked; dxInferAllSlotTypes(&e, skip_inst, vp); e.fn = fn;
  if (is_pixel) {
    dxSetupPixelSigs(&e, skip_inst, reflect_out);
    if (e.failed) goto cleanup;
  }

  // 2. Create prologue block + one DxilMod block per reachable V2Block in RPO order
  e.prologue_bb = dxilAddBlock(e.m);
  uint32_t entry = e.prologue_bb, grid = 0;
  if (vertex) {
    dxilSetBlock(e.m, entry);
    dxMeshInit(&e, reflect_out, 0);
    if (e.failed) goto cleanup;
  }
  if (mesh) {
    dxilSetBlock(e.m, entry);
    dxMeshInit(&e, reflect_out, paired);
    if (e.failed) goto cleanup;
    grid = dxilAddBlock(e.m);
    dxilSetBlock(e.m, grid);
    e.ms_number = dxMeshNumber(&e);
    entry = dxilCurBlock(e.m);
  }
  if (paired && !dxPairStart(&e, &high)) {
    dxFail(&e, "paired allocation"); goto cleanup;
  }
  if (is_pixel) {
    dxilSetBlock(e.m, e.prologue_bb);
    DxVal z32 = dxilConstI32(e.m, 0u);
    for (unsigned k = 0; k < 8u; k++) {
      if (e.ps_rt_sig[k] == UINT32_MAX) continue;
      for (unsigned ch = 0; ch < 4u; ch++) {
        e.ps_rt_slot[k][ch] = dxilAllocaI32(e.m);
        dxilStoreI32(e.m, e.ps_rt_slot[k][ch], z32);
      }
    }
    if (e.ps_depth_sig != UINT32_MAX) {
      e.ps_depth_slot = dxilAllocaI32(e.m);
      dxilStoreI32(e.m, e.ps_depth_slot, z32);
    }
    if (e.ps_stencil_sig != UINT32_MAX) {
      e.ps_stencil_slot = dxilAllocaI32(e.m);
      dxilStoreI32(e.m, e.ps_stencil_slot, z32);
    }
    if (e.ps_cov_sig != UINT32_MAX) {
      e.ps_cov_slot = dxilAllocaI32(e.m);
      dxilStoreI32(e.m, e.ps_cov_slot, dxilConstI32(e.m, ~0u));
    }
    if (e.ps_has_kills) {
      if (p->flags & GPU_F_STIPPLE) {
        DxVal xy[2];
        for (unsigned k = 0; k < 2; k++) {
          DxVal args[5] = { dxilConstI32(e.m, DXOP_LOAD_INPUT), dxilConstI32(e.m, e.ps_pos_sig),
                            z32, dxilConstI8(e.m, k), dxilConstUndef(e.m, DX_TY_I32) };
          DxVal u = dxilCast(e.m, DX_TY_I32, DX_CAST_FPTOUI, dxilCall(e.m, DX_FN_LOAD_INPUT_F32, args, 5));
          xy[k] = dxilBinop(e.m, DX_TY_I32, DX_BIN_AND, u, dxilConstI32(e.m, 1), 0);
        }
        DxVal y = dxilBinop(e.m, DX_TY_I32, DX_BIN_SHL, xy[1], dxilConstI32(e.m, 1), 0);
        DxVal idx = dxilBinop(e.m, DX_TY_I32, DX_BIN_OR, xy[0], y, 0);
        DxVal bit = dxilBinop(e.m, DX_TY_I32, DX_BIN_SHL, dxilConstI32(e.m, 1), idx, 0);
        DxVal hit = dxilBinop(e.m, DX_TY_I32, DX_BIN_AND, dxGetUserWord(&e, 104), bit, 0);
        e.ps_covered = dxilCmp(e.m, DX_ICMP_NE, hit, z32);
      }
      e.ps_valid_slot = dxilAllocaI32(e.m);
      dxilStoreI32(e.m, e.ps_valid_slot, dxilConstI32(e.m, 1u));
    }
  }
  for (uint32_t b = 0; b < fn->nblock; b++) { e.blk_entry[b] = UINT32_MAX; e.blk_exit[b] = UINT32_MAX; }
  for (uint32_t ri = 0; ri < fn->nrpo; ri++) {
    uint32_t b = fn->rpo[ri];
    uint32_t dbb = dxilAddBlock(e.m);
    e.blk_entry[b] = dbb;
    e.blk_exit[b] = dbb;
  }

  // 3. Emit PHI stubs at block entry for all live non-skipped PHIs
  for (uint32_t ri = 0; ri < fn->nrpo; ri++) {
    uint32_t b = fn->rpo[ri];
    const V2Block *bk = &fn->blocks[b];
    dxilSetBlock(e.m, e.blk_entry[b]);
    for (uint32_t pi = 0; pi < bk->nphi; pi++) {
      uint32_t iid = bk->phis[pi];
      if (skip_inst[iid]) continue;
      const V2Inst *in = &fn->insts[iid];
      DxType ty = dxValType(fn, in->dst);
      if (ty == DX_TY_I64) dxilAddSfi0(e.m, DX_SFI_INT64_OPS);
      e.vmap[in->dst] = dxilPhi(e.m, ty);
      if (paired) high.vmap[in->dst] = dxilPhi(e.m, ty);
    }
  }

  uint8_t *own_blk = NULL, *own_any = NULL;
  if ((dxLean() & LEAN_OWN) && is_pixel && !one_lane && fn->reducible) {
    own_blk = (uint8_t *)calloc(fn->nblock + 1u, 1u);
    own_any = (uint8_t *)calloc(fn->ninst + 1u, 1u);
    if (own_blk && own_any) v2PlanPromotions((V2Func *)fn, own_blk, own_any);   // writes the use counts again and works in the truth table, nothing else
    else { free(own_blk); free(own_any); own_blk = own_any = NULL; }
  }

  if ((dxLean() & LEAN_HELPERS) && is_pixel) dxilWaveHelpers(e.m);
  // Without Apple's tools the programs of the Metal text come this way too. That text asks the quad, helper pixels included, and none of them is in xn_helper_pixels.h: the reads themselves decide.
  else if (is_pixel && shaderNoMetalTools()) { unsigned pictures = 0, near = gpuc2NeighbourGaps(fn, &pictures); if (near || pictures) dxilWaveHelpers(e.m); }
  { static int tell = -1;
    if (tell < 0) tell = getenv("XNATIVE_HELPER_GAPS") != NULL;
    if (tell && is_pixel) { unsigned s = 0, g = gpuc2NeighbourGaps(fn, &s); fprintf(stderr, "[HELPER_GAPS] neighbours %u pictures %u, helpers %s\n", g, s, dxLean() & LEAN_HELPERS ? "asked" : "left out"); } }

  if ((dxLean() & LEAN_ONCE) && p->stage == GPU_COMPUTE && !paired) e.once = once = dxOncePlan(&e, skip_inst);
  if (once && getenv("XNATIVE_ONCE_TELL")) { unsigned r = 0, g = 0; for (uint32_t i = 0; i < once->n; i++) if (once->g[i].reads > 1u) { g++; r += once->g[i].reads; } fprintf(stderr, "[ONCE] descriptors %u of %u, reads %u\n", g, once->n, r); }

  // 4. Emit all live instructions in RPO order
  DxSelDiag *seld = NULL;
  { const char *de = getenv("XNATIVE_GPUC_OPT_DIAG"); if (de && de[0] == '1') { seld = calloc(1, sizeof *seld); if (seld) { seld->on = 1; seld->mark = g_dxil_diag_nsel; } } }
  const V2Inst *seld_prev = NULL;
  for (uint32_t ri = 0; ri < fn->nrpo && !e.failed; ri++) {
    uint32_t b = fn->rpo[ri];
    const V2Block *bk = &fn->blocks[b];
    // Between two blocks a more urgent translation may run on another thread (xn_between.h). Everything this one has
    // made so far is in `e` and its module, which that thread never sees; t_dx_lean is thread-local.
    xnBetween(XN_BETWEEN_STEP);
    dxilSetBlock(e.m, e.blk_entry[b]);
    int terminated = 0;

    for (uint32_t k = 0; k < bk->ninst && !e.failed; k++) {
      uint32_t iid = bk->insts[k];
      if (skip_inst[iid]) continue;
      const V2Inst *in = &fn->insts[iid];
      const V2Val *av = fn->args + in->arg_off;
      if (in->kind == V2_OP_JUMP || in->kind == V2_OP_BRANCH || in->kind == V2_OP_END) dxOnceAt(&e, b);
      if (seld) { dxSelDiagNote(seld, fn, seld_prev); seld_prev = in; }

      if (paired && (in->kind == V2_OP_ANY || in->kind == V2_OP_BALLOT ||
                     in->kind == V2_OP_READFIRSTLANE || in->kind == V2_OP_READLANE ||
                     (in->kind == V2_OP_PIXEL_REDUCE && (in->aux0 & 0x100u)))) {
        DxVal lo = dxGetVal(&e, av[0]);
        DxVal arg = in->nargs >= 2u ? dxGetVal(&e, av[1]) : DX_VAL_NONE;
        if (in->kind == V2_OP_PIXEL_REDUCE) arg = in->aux0 & 255u;
        dxFlipHalf(&e, &high);
        DxVal hi = dxGetVal(&e, av[0]);
        DxVal arg_hi = in->nargs >= 2u ? dxGetVal(&e, av[1]) : DX_VAL_NONE;
        dxFlipHalf(&e, &high);
        e.vmap[in->dst] = high.vmap[in->dst] = dxPairExchange(&e, in->kind, lo, hi, arg, arg_hi);
        continue;
      }
      if (own && own[iid]) { e.vmap[in->dst] = dxGetVal(&e, av[0]); continue; }
      if ((!one_lane || one_keep[iid] == 1u) && (fn->c->tg64 || (mesh && one_lane)) && (in->kind == V2_OP_ANY || in->kind == V2_OP_BALLOT ||
                          in->kind == V2_OP_READFIRSTLANE || in->kind == V2_OP_READLANE)) {
        DxVal arg = in->nargs >= 2u ? dxGetVal(&e, av[1]) : DX_VAL_NONE;
        e.vmap[in->dst] = dxTgExchange(&e, in->kind, dxGetVal(&e, av[0]), arg, mesh && one_lane);
        if (mesh) e.blk_exit[b] = dxilCurBlock(e.m);
        continue;
      }
      // The legacy vertex path models one guest lane per vertex.
      if (vertex) {
        switch (in->kind) {
          case V2_OP_READLANE: case V2_OP_READFIRSTLANE: case V2_OP_ANY: case V2_OP_WQM:
            e.vmap[in->dst] = dxGetVal(&e, av[0]); continue;
          case V2_OP_BALLOT:
            if (in->type == V2_T_U64) dxilAddSfi0(e.m, DX_SFI_INT64_OPS);
            e.vmap[in->dst] = in->type != V2_T_U64 && in->aux0 == 1 ? dxilConstI32(e.m, 0) :
                dxilCast(e.m, dxValType(fn, in->dst), DX_CAST_ZEXT, dxGetVal(&e, av[0]));
            continue;
          case V2_OP_DPP: case V2_OP_DPP_VALID: case V2_OP_PERMLANE: case V2_OP_LDS_OP: case V2_OP_PIXEL_REDUCE:
          case V2_OP_WRITELANE: case V2_OP_MBCNT: case V2_OP_BARRIER:
            dxFail(&e, "vertex lane operation"); continue;
          default: break;
        }
      }
      int half = 0;
emit_half:
      switch (in->kind) {
        case V2_OP_NOP: break;
        case V2_OP_PARAM:
          dxEmitParam(&e, in);
          break;
        case V2_OP_CONST:
          if (in->type == V2_T_BOOL) e.vmap[in->dst] = dxilConstI1(e.m, in->imm64 != 0ull);
          else if (in->type == V2_T_U64) { dxilAddSfi0(e.m, DX_SFI_INT64_OPS); e.vmap[in->dst] = dxilConstI64(e.m, in->imm64); }
          else e.vmap[in->dst] = dxilConstI32(e.m, (uint32_t)in->imm64);
          break;
        case V2_OP_TABLE: {   // bit x of a word is one bit of the answer for x
          if (!tables || in->aux0 >= tables->nval) { dxFail(&e, "table"); break; }
          DxTablePart part[32]; uint32_t always = 0;
          const unsigned parts = dxTableParts(tables->val[in->aux0], part, &always);
          const DxVal x = dxGetVal(&e, av[0]), one = dxilConstI32(e.m, 1u), none = dxilConstI32(e.m, 0u);
          DxVal sum = always || !parts ? dxilConstI32(e.m, always) : DX_VAL_NONE;
          for (unsigned k = 0; k < parts; k++) {
            const DxVal bit = dxilBinop(e.m, DX_TY_I32, DX_BIN_AND, dxilBinop(e.m, DX_TY_I32, DX_BIN_LSHR, dxilConstI32(e.m, part[k].word), x, 0u), one, 0u);
            const uint32_t m = part[k].mask;
            const DxVal v = m == 1u ? bit : m & (m - 1u) ? dxilSelect(e.m, DX_TY_I32, dxilCmp(e.m, DX_ICMP_NE, bit, none), dxilConstI32(e.m, m), none) : dxilBinop(e.m, DX_TY_I32, DX_BIN_SHL, bit, dxilConstI32(e.m, (uint32_t)__builtin_ctz(m)), 0u);
            sum = sum == DX_VAL_NONE ? v : dxilBinop(e.m, DX_TY_I32, DX_BIN_OR, sum, v, 0u);
          }
          e.vmap[in->dst] = in->type == V2_T_BOOL ? dxilCmp(e.m, DX_ICMP_NE, sum, none) : sum;
          break;
        }
        case V2_OP_COPY:
        case V2_OP_BITCAST:
          e.vmap[in->dst] = dxGetVal(&e, av[0]);
          break;
        case V2_OP_PSEL:
        case V2_OP_SELECT: {
          DxType ty = dxValType(fn, in->dst);
          e.vmap[in->dst] = dxilSelect(e.m, ty, dxGetVal(&e, av[0]), dxGetVal(&e, av[1]), dxGetVal(&e, av[2]));
          break;
        }
        case V2_OP_PACK2: {
          dxilAddSfi0(e.m, DX_SFI_INT64_OPS);
          DxVal lo = dxilCast(e.m, DX_TY_I64, DX_CAST_ZEXT, dxGetVal(&e, av[0]));
          DxVal hi = dxilBinop(e.m, DX_TY_I64, DX_BIN_SHL, dxilCast(e.m, DX_TY_I64, DX_CAST_ZEXT, dxGetVal(&e, av[1])), dxilConstI64(e.m, 32ull), 0u);
          e.vmap[in->dst] = dxilBinop(e.m, DX_TY_I64, DX_BIN_OR, lo, hi, 0u);
          break;
        }
        case V2_OP_EXTRACT_LO:
          e.vmap[in->dst] = dxilCast(e.m, DX_TY_I32, DX_CAST_TRUNC, dxGetVal(&e, av[0]));
          break;
        case V2_OP_EXTRACT_HI:
          e.vmap[in->dst] = dxilCast(e.m, DX_TY_I32, DX_CAST_TRUNC, dxilBinop(e.m, DX_TY_I64, DX_BIN_LSHR, dxGetVal(&e, av[0]), dxilConstI64(e.m, 32ull), 0u));
          break;
        case V2_OP_RESULT_PART: {
          V2Val base = av[0];
          int32_t midx = (base < fn->nval) ? e.mres_idx[base] : -1;
          if (midx >= 0 && in->aux0 < e.mres[midx].nparts) {
            e.vmap[in->dst] = e.mres[midx].parts[in->aux0];
          } else {
            dxFail(&e, "RESULT_PART missing base v%u part %u", base, in->aux0);
          }
          break;
        }
        case V2_OP_BOOL_NOT:   e.vmap[in->dst] = dxilBinop(e.m, DX_TY_I1, DX_BIN_XOR, dxGetVal(&e, av[0]), dxilConstI1(e.m, true), 0u); break;
        case V2_OP_BOOL_AND:   e.vmap[in->dst] = dxilBinop(e.m, DX_TY_I1, DX_BIN_AND, dxGetVal(&e, av[0]), dxGetVal(&e, av[1]), 0u); break;
        case V2_OP_BOOL_OR:    e.vmap[in->dst] = dxilBinop(e.m, DX_TY_I1, DX_BIN_OR, dxGetVal(&e, av[0]), dxGetVal(&e, av[1]), 0u); break;
        case V2_OP_BOOL_XOR:   e.vmap[in->dst] = dxilBinop(e.m, DX_TY_I1, DX_BIN_XOR, dxGetVal(&e, av[0]), dxGetVal(&e, av[1]), 0u); break;
        case V2_OP_BOOL_ANDN2: e.vmap[in->dst] = dxilBinop(e.m, DX_TY_I1, DX_BIN_AND, dxGetVal(&e, av[0]), dxilBinop(e.m, DX_TY_I1, DX_BIN_XOR, dxGetVal(&e, av[1]), dxilConstI1(e.m, true), 0u), 0u); break;
        case V2_OP_BOOL_ORN2:  e.vmap[in->dst] = dxilBinop(e.m, DX_TY_I1, DX_BIN_OR, dxGetVal(&e, av[0]), dxilBinop(e.m, DX_TY_I1, DX_BIN_XOR, dxGetVal(&e, av[1]), dxilConstI1(e.m, true), 0u), 0u); break;
        case V2_OP_BOOL_NAND:  e.vmap[in->dst] = dxilBinop(e.m, DX_TY_I1, DX_BIN_XOR, dxilBinop(e.m, DX_TY_I1, DX_BIN_AND, dxGetVal(&e, av[0]), dxGetVal(&e, av[1]), 0u), dxilConstI1(e.m, true), 0u); break;
        case V2_OP_BOOL_NOR:   e.vmap[in->dst] = dxilBinop(e.m, DX_TY_I1, DX_BIN_XOR, dxilBinop(e.m, DX_TY_I1, DX_BIN_OR, dxGetVal(&e, av[0]), dxGetVal(&e, av[1]), 0u), dxilConstI1(e.m, true), 0u); break;
        case V2_OP_BOOL_XNOR:  e.vmap[in->dst] = dxilCmp(e.m, DX_ICMP_EQ, dxGetVal(&e, av[0]), dxGetVal(&e, av[1])); break;
        case V2_OP_WQM: {
          if (one_lane && p->stage == GPU_COMPUTE) { e.vmap[in->dst] = dxilConstI1(e.m, true); break; }   // the proof takes it only where the mask is all lanes
          dxilAddSfi0(e.m, DX_SFI_WAVE_OPS);
          if (is_pixel && (fn->c->p->flags & GPU_F_PROVEN)) { e.vmap[in->dst] = dxQuadAny(&e, dxGetVal(&e, av[0])); break; }   // two exchanges instead of four reads; not for all with LEAN_QUAD: the short pixel forms in play stay as they are
          if (is_pixel) {
            DxVal x32 = dxilCast(e.m, DX_TY_I32, DX_CAST_ZEXT, dxGetVal(&e, av[0]));
            DxVal q0a[3] = { dxilConstI32(e.m, DXOP_QUAD_READ_LANE), x32, dxilConstI32(e.m, 0u) };
            DxVal q1a[3] = { dxilConstI32(e.m, DXOP_QUAD_READ_LANE), x32, dxilConstI32(e.m, 1u) };
            DxVal q2a[3] = { dxilConstI32(e.m, DXOP_QUAD_READ_LANE), x32, dxilConstI32(e.m, 2u) };
            DxVal q3a[3] = { dxilConstI32(e.m, DXOP_QUAD_READ_LANE), x32, dxilConstI32(e.m, 3u) };
            DxVal o01 = dxilBinop(e.m, DX_TY_I32, DX_BIN_OR,
                                  dxilCall(e.m, DX_FN_QUAD_READ_LANE_I32, q0a, 3u),
                                  dxilCall(e.m, DX_FN_QUAD_READ_LANE_I32, q1a, 3u), 0u);
            DxVal o23 = dxilBinop(e.m, DX_TY_I32, DX_BIN_OR,
                                  dxilCall(e.m, DX_FN_QUAD_READ_LANE_I32, q2a, 3u),
                                  dxilCall(e.m, DX_FN_QUAD_READ_LANE_I32, q3a, 3u), 0u);
            e.vmap[in->dst] = dxilCmp(e.m, DX_ICMP_NE, dxilBinop(e.m, DX_TY_I32, DX_BIN_OR, o01, o23, 0u), dxilConstI32(e.m, 0u));
          } else {
            DxVal ba[2] = { dxilConstI32(e.m, DXOP_WAVE_BALLOT), dxGetVal(&e, av[0]) };
            DxVal bal = dxilExtractElem(e.m, DX_TY_I32, dxilCall(e.m, DX_FN_WAVE_BALLOT, ba, 2u), dxilConstI32(e.m, 0u));
            DxVal la[1] = { dxilConstI32(e.m, DXOP_WAVE_LANE_IDX) };
            DxVal qbase = dxilBinop(e.m, DX_TY_I32, DX_BIN_AND, dxilCall(e.m, DX_FN_WAVE_LANE_IDX, la, 1u), dxilConstI32(e.m, ~3u), 0u);
            DxVal qmask = dxilBinop(e.m, DX_TY_I32, DX_BIN_SHL, dxilConstI32(e.m, 0xfu), qbase, 0u);
            e.vmap[in->dst] = dxilCmp(e.m, DX_ICMP_NE, dxilBinop(e.m, DX_TY_I32, DX_BIN_AND, bal, qmask, 0u), dxilConstI32(e.m, 0u));
          }
          break;
        }
        case V2_OP_NONHELPER: {
          if (is_pixel) {
            DxVal ha[1] = { dxilConstI32(e.m, DXOP_IS_HELPER_LANE) };
            DxVal is_h = dxilCall(e.m, DX_FN_IS_HELPER_LANE, ha, 1u);
            e.vmap[in->dst] = dxilBinop(e.m, DX_TY_I1, DX_BIN_XOR, is_h, dxilConstI1(e.m, true), 0u);
            if (p->flags & GPU_F_STIPPLE)
              e.vmap[in->dst] = dxilBinop(e.m, DX_TY_I1, DX_BIN_AND, e.vmap[in->dst], e.ps_covered, 0);
          } else {
            e.vmap[in->dst] = dxilConstI1(e.m, true);
          }
          break;
        }
        case V2_OP_INTERP:
          if (!is_pixel) { dxFail(&e, "INTERP outside pixel"); break; }
          if (in->nargs && !(in->aux1 & 192u) && !(dxLean() & LEAN_PLANE)) { dxFail(&e, "numeric interpolation requires MSL"); break; }
          dxEmitPsInterp(&e, in);
          break;
        case V2_OP_VFETCH: dxVertexFetch(&e, in); break;
        case V2_OP_SENDMSG:
          if (!mesh) dxFail(&e, "SENDMSG outside mesh");
          else dxilStoreI32(e.m, e.ms_count, dxGetVal(&e, av[0]));
          break;
        case V2_OP_EXPORT:
          if (mesh || vertex) { dxMeshExport(&e, in, half); break; }
          if (!is_pixel) { dxFail(&e, "EXPORT outside pixel"); break; }
          dxEmitPsExport(&e, in, b);
          break;
        case V2_OP_KILL:
          if (!is_pixel) { dxFail(&e, "KILL outside pixel"); break; }
          if (e.ps_valid_slot != DX_VAL_NONE) {
            dxilStoreI32(e.m, e.ps_valid_slot, dxilCast(e.m, DX_TY_I32, DX_CAST_ZEXT, dxGetVal(&e, av[0])));
          }
          break;
        case V2_OP_SALU:       e.vmap[in->dst] = dxEmitSalu(&e, in); break;
        case V2_OP_CMP:        e.vmap[in->dst] = dxEmitCmp(&e, in); break;
        case V2_OP_MUL_LEGACY:
        case V2_OP_MAD_LEGACY:
        case V2_OP_VALU:       e.vmap[in->dst] = dxEmitValu(&e, in); break;
        case V2_OP_CARRY_ADD:
        case V2_OP_CARRY_SUB: {
          int is_sub = (in->kind == V2_OP_CARRY_SUB);
          int has_ci = (in->aux0 != 0u);
          DxVal r32 = dxilBinop(e.m, DX_TY_I32, is_sub ? DX_BIN_SUB : DX_BIN_ADD, dxGetVal(&e, av[0]), dxGetVal(&e, av[1]), 0u);
          if (has_ci) {
            DxVal ci = dxilCast(e.m, DX_TY_I32, DX_CAST_ZEXT, dxGetVal(&e, av[2]));
            r32 = dxilBinop(e.m, DX_TY_I32, is_sub ? DX_BIN_SUB : DX_BIN_ADD, r32, ci, 0u);
          }
          e.vmap[in->dst] = r32;
          break;
        }
        case V2_OP_CARRY_OUT: {
          if (in->aux0 == V2_VSUB_MAD_U64_U32) {
            dxilAddSfi0(e.m, DX_SFI_INT64_OPS);
            DxVal p = dxilBinop(e.m, DX_TY_I64, DX_BIN_MUL,
                                dxilCast(e.m, DX_TY_I64, DX_CAST_ZEXT, dxGetVal(&e, av[0])),
                                dxilCast(e.m, DX_TY_I64, DX_CAST_ZEXT, dxGetVal(&e, av[1])), 0u);
            e.vmap[in->dst] = dxilCmp(e.m, DX_ICMP_ULT, dxGetVal(&e, av[2]), p);
          } else {
            int is_sub = (in->aux0 & 1u) != 0u, has_ci = (in->aux0 & 2u) != 0u;
            DxVal a0 = dxGetVal(&e, av[0]);
            if (is_sub) {
              DxVal a1 = dxGetVal(&e, av[1]);
              DxVal c1 = dxilCmp(e.m, DX_ICMP_UGT, a1, a0);
              if (has_ci) {
                DxVal c2 = dxilBinop(e.m, DX_TY_I1, DX_BIN_AND, dxGetVal(&e, av[3]), dxilCmp(e.m, DX_ICMP_EQ, a1, a0), 0u);
                e.vmap[in->dst] = dxilBinop(e.m, DX_TY_I1, DX_BIN_OR, c1, c2, 0u);
              } else {
                e.vmap[in->dst] = c1;
              }
            } else {
              DxVal r = dxGetVal(&e, av[2]);
              DxVal c1 = dxilCmp(e.m, DX_ICMP_ULT, r, a0);
              if (has_ci) {
                DxVal c2 = dxilBinop(e.m, DX_TY_I1, DX_BIN_AND, dxGetVal(&e, av[3]), dxilCmp(e.m, DX_ICMP_EQ, r, a0), 0u);
                e.vmap[in->dst] = dxilBinop(e.m, DX_TY_I1, DX_BIN_OR, c1, c2, 0u);
              } else {
                e.vmap[in->dst] = c1;
              }
            }
          }
          break;
        }
        case V2_OP_ANY: {
          if (own_any && own_any[iid]) break;
          if (one_lane && !one_keep[iid]) { e.vmap[in->dst] = dxGetVal(&e, av[0]); break; }
          if (one_lane && one_keep[iid] == 2u) { e.vmap[in->dst] = dxQuadAny(&e, dxGetVal(&e, av[0])); break; }
          if ((dxLean() & LEAN_QUAD_GROUP) && is_pixel) {
            DxVal q = dxilCast(e.m, DX_TY_I32, DX_CAST_ZEXT, dxGetVal(&e, av[0]));
            q = dxilBinop(e.m, DX_TY_I32, DX_BIN_OR, q, dxLeanQuadRead(&e, q, 0xb1u), 0u);
            q = dxilBinop(e.m, DX_TY_I32, DX_BIN_OR, q, dxLeanQuadRead(&e, q, 0x4eu), 0u);
            e.vmap[in->dst] = dxilCmp(e.m, DX_ICMP_NE, q, dxilConstI32(e.m, 0u));
            break;
          }
          dxilAddSfi0(e.m, DX_SFI_WAVE_OPS);
          DxVal wa[2] = { dxilConstI32(e.m, DXOP_WAVE_ANY_TRUE), dxGetVal(&e, av[0]) };
          e.vmap[in->dst] = dxilCall(e.m, DX_FN_WAVE_ANY_TRUE, wa, 2u);
          break;
        }
        case V2_OP_BALLOT: {
          if (one_lane && !is_pixel) {   // only compared with none (dxBallotAsk)
            if (in->type == V2_T_U64) dxilAddSfi0(e.m, DX_SFI_INT64_OPS);
            e.vmap[in->dst] = dxilCast(e.m, dxValType(fn, in->dst), DX_CAST_ZEXT, one_keep[iid] == 2u ? dxQuadAny(&e, dxGetVal(&e, av[0])) : dxGetVal(&e, av[0]));
            break;
          }
          dxilAddSfi0(e.m, DX_SFI_WAVE_OPS);
          DxVal ba[2] = { dxilConstI32(e.m, DXOP_WAVE_BALLOT), dxGetVal(&e, av[0]) };
          DxVal v4 = dxilCall(e.m, DX_FN_WAVE_BALLOT, ba, 2u);
          DxVal lo = dxilExtractElem(e.m, DX_TY_I32, v4, dxilConstI32(e.m, 0u));
          if (in->type == V2_T_U64) { dxilAddSfi0(e.m, DX_SFI_INT64_OPS); e.vmap[in->dst] = dxilCast(e.m, DX_TY_I64, DX_CAST_ZEXT, lo); }
          else e.vmap[in->dst] = lo;
          break;
        }
        case V2_OP_MASK_BIT: {
          if (!is_pixel && !vertex && fn->wave64 && in->nargs == 2u) {
            DxVal l64 = dxilBinop(e.m, DX_TY_I32, DX_BIN_AND, dxGetFlatTid(&e), dxilConstI32(e.m, 63u), 0u);
            DxVal is_lo = dxilCmp(e.m, DX_ICMP_ULT, l64, dxilConstI32(e.m, 32u));
            DxVal mv = dxilSelect(e.m, DX_TY_I32, is_lo, dxGetVal(&e, av[0]), dxGetVal(&e, av[1]));
            DxVal l31 = dxilBinop(e.m, DX_TY_I32, DX_BIN_AND, l64, dxilConstI32(e.m, 31u), 0u);
            DxVal bit = dxilBinop(e.m, DX_TY_I32, DX_BIN_AND, dxilBinop(e.m, DX_TY_I32, DX_BIN_LSHR, mv, l31, 0u), dxilConstI32(e.m, 1u), 0u);
            e.vmap[in->dst] = dxilCmp(e.m, DX_ICMP_NE, bit, dxilConstI32(e.m, 0u));
          } else {
            DxVal lane = dxGetLaneIdx(&e);
            DxVal mv = dxGetVal(&e, av[0]);
            if (dxValType(fn, av[0]) == DX_TY_I64) mv = dxilCast(e.m, DX_TY_I32, DX_CAST_TRUNC, mv);
            DxVal bit = dxilBinop(e.m, DX_TY_I32, DX_BIN_AND, dxilBinop(e.m, DX_TY_I32, DX_BIN_LSHR, mv, lane, 0u), dxilConstI32(e.m, 1u), 0u);
            e.vmap[in->dst] = dxilCmp(e.m, DX_ICMP_NE, bit, dxilConstI32(e.m, 0u));
          }
          break;
        }
        case V2_OP_READFIRSTLANE: {
          if (one_lane && !one_keep[iid]) { e.vmap[in->dst] = dxGetVal(&e, av[0]); break; }
          dxilAddSfi0(e.m, DX_SFI_WAVE_OPS);
          V2Val ev = (in->nargs >= 2u) ? av[1] : V2_VAL_NONE;
          if (ev >= fn->nval || fn->val_bdd[ev] == BDD_TRUE) {
            DxVal ra[2] = { dxilConstI32(e.m, DXOP_WAVE_READ_FIRST), dxGetVal(&e, av[0]) };
            e.vmap[in->dst] = dxilCall(e.m, DX_FN_WAVE_READ_FIRST_I32, ra, 2u);
          } else {
            DxVal ba[2] = { dxilConstI32(e.m, DXOP_WAVE_BALLOT), dxGetVal(&e, ev) };
            DxVal b32 = dxilExtractElem(e.m, DX_TY_I32, dxilCall(e.m, DX_FN_WAVE_BALLOT, ba, 2u), dxilConstI32(e.m, 0u));
            DxVal nz = dxilCmp(e.m, DX_ICMP_NE, b32, dxilConstI32(e.m, 0u));
            DxVal first = dxilSelect(e.m, DX_TY_I32, nz, dxCallUnaryBits(&e, DXOP_FIRSTBIT_LO, b32), dxilConstI32(e.m, 0u));
            DxVal ra[3] = { dxilConstI32(e.m, DXOP_WAVE_READ_LANE), dxGetVal(&e, av[0]), first };
            e.vmap[in->dst] = dxilCall(e.m, DX_FN_WAVE_READ_LANE_I32, ra, 3u);
          }
          break;
        }
        case V2_OP_READLANE: {
          dxilAddSfi0(e.m, DX_SFI_WAVE_OPS);
          DxVal lane = dxilBinop(e.m, DX_TY_I32, DX_BIN_AND, dxGetVal(&e, av[1]), dxilConstI32(e.m, 31u), 0u);
          DxVal ra[3] = { dxilConstI32(e.m, DXOP_WAVE_READ_LANE), dxGetVal(&e, av[0]), lane };
          e.vmap[in->dst] = dxilCall(e.m, DX_FN_WAVE_READ_LANE_I32, ra, 3u);
          break;
        }
        case V2_OP_WRITELANE: {
          DxVal lane = fn->c->tg64 ? dxGetFlatTid(&e) : dxGetLaneIdx(&e);
          if (paired || (mesh && fn->c->tg64)) lane = dxilBinop(e.m, DX_TY_I32, DX_BIN_AND, lane, dxilConstI32(e.m, 63), 0);
          DxVal tgt = dxilBinop(e.m, DX_TY_I32, DX_BIN_AND, dxGetVal(&e, av[1]), dxilConstI32(e.m, fn->c->tg64 ? 63u : 31u), 0u);
          e.vmap[in->dst] = dxilSelect(e.m, DX_TY_I32, dxilCmp(e.m, DX_ICMP_EQ, lane, tgt), dxGetVal(&e, av[0]), dxGetVal(&e, av[2]));
          break;
        }
        case V2_OP_MBCNT: {
          int hi = (in->aux0 & 1u) != 0u;
          int all1 = (in->aux0 & 2u) != 0u;
          if (!fn->wave64 || is_pixel) {
            if (hi) { e.vmap[in->dst] = dxGetVal(&e, av[1]); break; }
            DxVal lane = dxGetLaneIdx(&e);
            if (all1) {
              e.vmap[in->dst] = dxilBinop(e.m, DX_TY_I32, DX_BIN_ADD, lane, dxGetVal(&e, av[1]), 0u);
              break;
            }
            DxVal lmask = dxilBinop(e.m, DX_TY_I32, DX_BIN_SUB, dxilBinop(e.m, DX_TY_I32, DX_BIN_SHL, dxilConstI32(e.m, 1u), lane, 0u), dxilConstI32(e.m, 1u), 0u);
            DxVal bits = dxilBinop(e.m, DX_TY_I32, DX_BIN_AND, dxGetVal(&e, av[0]), lmask, 0u);
            e.vmap[in->dst] = dxilBinop(e.m, DX_TY_I32, DX_BIN_ADD, dxCallUnaryBits(&e, DXOP_COUNTBITS, bits), dxGetVal(&e, av[1]), 0u);
          } else {
            DxVal lane = dxilBinop(e.m, DX_TY_I32, DX_BIN_AND, dxGetFlatTid(&e), dxilConstI32(e.m, 63u), 0u);
            if (all1) {
              DxVal cnt;
              if (hi) {
                DxVal gt32 = dxilCmp(e.m, DX_ICMP_UGT, lane, dxilConstI32(e.m, 32u));
                cnt = dxilSelect(e.m, DX_TY_I32, gt32, dxilBinop(e.m, DX_TY_I32, DX_BIN_SUB, lane, dxilConstI32(e.m, 32u), 0u), dxilConstI32(e.m, 0u));
              } else {
                DxVal lt32 = dxilCmp(e.m, DX_ICMP_ULT, lane, dxilConstI32(e.m, 32u));
                cnt = dxilSelect(e.m, DX_TY_I32, lt32, lane, dxilConstI32(e.m, 32u));
              }
              e.vmap[in->dst] = dxilBinop(e.m, DX_TY_I32, DX_BIN_ADD, cnt, dxGetVal(&e, av[1]), 0u);
            } else {
              DxVal ge32 = dxilCmp(e.m, DX_ICMP_UGE, lane, dxilConstI32(e.m, 32u));
              DxVal l31 = dxilBinop(e.m, DX_TY_I32, DX_BIN_AND, lane, dxilConstI32(e.m, 31u), 0u);
              DxVal sub1 = dxilBinop(e.m, DX_TY_I32, DX_BIN_SUB, dxilBinop(e.m, DX_TY_I32, DX_BIN_SHL, dxilConstI32(e.m, 1u), l31, 0u), dxilConstI32(e.m, 1u), 0u);
              DxVal lmask = hi ? dxilSelect(e.m, DX_TY_I32, ge32, sub1, dxilConstI32(e.m, 0u))
                               : dxilSelect(e.m, DX_TY_I32, ge32, dxilConstI32(e.m, ~0u), sub1);
              DxVal bits = dxilBinop(e.m, DX_TY_I32, DX_BIN_AND, dxGetVal(&e, av[0]), lmask, 0u);
              e.vmap[in->dst] = dxilBinop(e.m, DX_TY_I32, DX_BIN_ADD, dxCallUnaryBits(&e, DXOP_COUNTBITS, bits), dxGetVal(&e, av[1]), 0u);
            }
          }
          break;
        }
        case V2_OP_PERMLANE: {
          int is_x = (in->aux0 & 1u) != 0u, fi = (in->aux0 & 2u) != 0u, bc = (in->aux0 & 4u) != 0u;
          DxVal lane = dxGetLaneIdx(&e);
          DxVal hi8 = dxilCmp(e.m, DX_ICMP_NE, dxilBinop(e.m, DX_TY_I32, DX_BIN_AND, lane, dxilConstI32(e.m, 8u), 0u), dxilConstI32(e.m, 0u));
          DxVal tbl = dxilSelect(e.m, DX_TY_I32, hi8, dxGetVal(&e, av[2]), dxGetVal(&e, av[1]));
          DxVal sh = dxilBinop(e.m, DX_TY_I32, DX_BIN_SHL, dxilBinop(e.m, DX_TY_I32, DX_BIN_AND, lane, dxilConstI32(e.m, 7u), 0u), dxilConstI32(e.m, 2u), 0u);
          DxVal pli = dxilBinop(e.m, DX_TY_I32, DX_BIN_AND, dxilBinop(e.m, DX_TY_I32, DX_BIN_LSHR, tbl, sh, 0u), dxilConstI32(e.m, 15u), 0u);
          DxVal half = dxilBinop(e.m, DX_TY_I32, DX_BIN_AND, lane, dxilConstI32(e.m, 16u), 0u);
          if (is_x) half = dxilBinop(e.m, DX_TY_I32, DX_BIN_XOR, half, dxilConstI32(e.m, 16u), 0u);
          DxVal pll = dxilBinop(e.m, DX_TY_I32, DX_BIN_OR, half, pli, 0u);
          DxVal ra[3] = { dxilConstI32(e.m, DXOP_WAVE_READ_LANE), dxGetVal(&e, av[0]), pll };
          DxVal plv = dxilCall(e.m, DX_FN_WAVE_READ_LANE_I32, ra, 3u);
          V2Val pev = (in->nargs >= 4u) ? av[3] : V2_VAL_NONE;
          int ex_true = fi || (pev < fn->nval && fn->val_bdd[pev] == BDD_TRUE);
          if (ex_true) {
            e.vmap[in->dst] = plv;
          } else {
            DxVal eb32 = dxilCast(e.m, DX_TY_I32, DX_CAST_ZEXT, dxGetVal(&e, av[3]));
            DxVal ra2[3] = { dxilConstI32(e.m, DXOP_WAVE_READ_LANE), eb32, pll };
            DxVal plc = dxilCmp(e.m, DX_ICMP_NE, dxilCall(e.m, DX_FN_WAVE_READ_LANE_I32, ra2, 3u), dxilConstI32(e.m, 0u));
            e.vmap[in->dst] = dxilSelect(e.m, DX_TY_I32, plc, plv, bc ? dxilConstI32(e.m, 0u) : dxGetVal(&e, av[4]));
          }
          break;
        }
        case V2_OP_DPP: {
          int eight = (in->aux1 & 1u) != 0u, fi = (in->aux1 & 2u) != 0u, bc = (in->aux1 & 4u) != 0u;
          const unsigned qk = (in->aux0 >> 8) & 511u;
          if (dxLeanQuadHere(&e) && !eight && dxLeanQuadPerm(qk)) {
            DxVal qv = dxLeanQuadRead(&e, dxGetVal(&e, av[0]), qk);
            if (bc && !fi && in->nargs >= 2u && !(av[1] < fn->nval && fn->val_bdd[av[1]] == BDD_TRUE))
              qv = dxilSelect(e.m, DX_TY_I32,
                              dxilCmp(e.m, DX_ICMP_NE, dxLeanQuadRead(&e, dxilCast(e.m, DX_TY_I32, DX_CAST_ZEXT, dxGetVal(&e, av[1])), qk), dxilConstI32(e.m, 0u)),
                              qv, dxilConstI32(e.m, 0u));
            e.vmap[in->dst] = qv;
            break;
          }
          DxVal lane = dxGetLaneIdx(&e);
          DxVal sl = DX_VAL_NONE, inb = DX_VAL_NONE;
          dxEmitDppLaneVal(&e, in->aux0, eight, lane, &sl, &inb);
          DxVal sl31 = dxilBinop(e.m, DX_TY_I32, DX_BIN_AND, sl, dxilConstI32(e.m, 31u), 0u);
          DxVal ra[3] = { dxilConstI32(e.m, DXOP_WAVE_READ_LANE), dxGetVal(&e, av[0]), sl31 };
          DxVal ds = dxilCall(e.m, DX_FN_WAVE_READ_LANE_I32, ra, 3u);
          V2Val dev = (in->nargs >= 2u) ? av[1] : V2_VAL_NONE;
          int ex_true = fi || (dev < fn->nval && fn->val_bdd[dev] == BDD_TRUE);
          if (bc) {
            DxVal ok = inb;
            if (!ex_true) {
              DxVal eb32 = dxilCast(e.m, DX_TY_I32, DX_CAST_ZEXT, dxGetVal(&e, av[1]));
              DxVal ra2[3] = { dxilConstI32(e.m, DXOP_WAVE_READ_LANE), eb32, sl31 };
              DxVal lv = dxilCmp(e.m, DX_ICMP_NE, dxilCall(e.m, DX_FN_WAVE_READ_LANE_I32, ra2, 3u), dxilConstI32(e.m, 0u));
              ok = dxilBinop(e.m, DX_TY_I1, DX_BIN_AND, lv, inb, 0u);
            }
            e.vmap[in->dst] = dxilSelect(e.m, DX_TY_I32, ok, ds, dxilConstI32(e.m, 0u));
          } else {
            e.vmap[in->dst] = ds;
          }
          break;
        }
        case V2_OP_DPP_VALID: {
          int eight = (in->aux1 & 1u) != 0u, fi = (in->aux1 & 2u) != 0u, bc = (in->aux1 & 4u) != 0u, has_en = (in->aux1 & 8u) != 0u;
          DxVal lane = dxGetLaneIdx(&e);
          DxVal sl = DX_VAL_NONE, inb = DX_VAL_NONE;
          dxEmitDppLaneVal(&e, in->aux0, eight, lane, &sl, &inb);
          DxVal de = dxilConstI1(e.m, true);
          if (has_en) {
            DxVal lane_b = (!is_pixel && !vertex && fn->wave64)
              ? dxilBinop(e.m, DX_TY_I32, DX_BIN_AND, dxGetFlatTid(&e), dxilConstI32(e.m, 63u), 0u)
              : lane;
            DxVal bm = dxilBinop(e.m, DX_TY_I32, DX_BIN_LSHR, dxilConstI32(e.m, in->aux0 >> 28),
                                 dxilBinop(e.m, DX_TY_I32, DX_BIN_LSHR, lane_b, dxilConstI32(e.m, 4u), 0u), 0u);
            DxVal rm = dxilBinop(e.m, DX_TY_I32, DX_BIN_LSHR, dxilConstI32(e.m, (in->aux0 >> 24) & 15u),
                                 dxilBinop(e.m, DX_TY_I32, DX_BIN_AND, dxilBinop(e.m, DX_TY_I32, DX_BIN_LSHR, lane_b, dxilConstI32(e.m, 2u), 0u), dxilConstI32(e.m, 3u), 0u), 0u);
            de = dxilCmp(e.m, DX_ICMP_NE, dxilBinop(e.m, DX_TY_I32, DX_BIN_AND, dxilBinop(e.m, DX_TY_I32, DX_BIN_AND, bm, rm, 0u), dxilConstI32(e.m, 1u), 0u), dxilConstI32(e.m, 0u));
          }
          if (bc) {
            e.vmap[in->dst] = de;
          } else {
            V2Val dev = (in->nargs >= 1u) ? av[0] : V2_VAL_NONE;
            int ex_true = fi || (dev < fn->nval && fn->val_bdd[dev] == BDD_TRUE);
            DxVal dv = inb;
            if (!ex_true) {
              DxVal sl31 = dxilBinop(e.m, DX_TY_I32, DX_BIN_AND, sl, dxilConstI32(e.m, 31u), 0u);
              DxVal eb32 = dxilCast(e.m, DX_TY_I32, DX_CAST_ZEXT, dxGetVal(&e, av[0]));
              DxVal ra2[3] = { dxilConstI32(e.m, DXOP_WAVE_READ_LANE), eb32, sl31 };
              DxVal lv = dxilCmp(e.m, DX_ICMP_NE, dxilCall(e.m, DX_FN_WAVE_READ_LANE_I32, ra2, 3u), dxilConstI32(e.m, 0u));
              dv = dxilBinop(e.m, DX_TY_I1, DX_BIN_AND, lv, inb, 0u);
            }
            e.vmap[in->dst] = dxilBinop(e.m, DX_TY_I1, DX_BIN_AND, de, dv, 0u);
          }
          break;
        }
        case V2_OP_PIXEL_REDUCE: {
          if (in->aux0 & 0x100u) {
            unsigned op = in->aux0 & 255u;
            if (!fn->c->tg64 || op >= 8u) { dxFail(&e, "unsupported reduction"); break; }
            e.vmap[in->dst] = dxTgExchange(&e, in->kind, dxGetVal(&e, av[0]), op, 0);
            if (mesh) e.blk_exit[b] = dxilCurBlock(e.m);
            break;
          }
          dxilAddSfi0(e.m, DX_SFI_WAVE_OPS);
          DxVal v = dxGetVal(&e, av[0]);
          unsigned ri = in->aux0;
          if (ri == 0u || ri == 1u || ri == 2u || ri == 3u || ri == 7u) {
            uint8_t op  = (ri == 7u) ? 0u : ((ri == 0u || ri == 2u) ? 2u : 3u); // 0=Sum, 2=Min, 3=Max
            uint8_t sop = (ri == 2u || ri == 3u) ? 0u : 1u; // 0=Signed, 1=Unsigned
            DxVal wa[4] = { dxilConstI32(e.m, DXOP_WAVE_ACTIVE_OP), v, dxilConstI8(e.m, op), dxilConstI8(e.m, sop) };
            e.vmap[in->dst] = dxilCall(e.m, DX_FN_WAVE_ACTIVE_OP_I32, wa, 4u);
          } else if (ri == 4u || ri == 5u || ri == 6u) {
            uint8_t op = (ri == 5u) ? 0u : (ri == 4u ? 1u : 2u); // 0=And, 1=Or, 2=Xor
            DxVal wa[3] = { dxilConstI32(e.m, DXOP_WAVE_ACTIVE_BIT), v, dxilConstI8(e.m, op) };
            e.vmap[in->dst] = dxilCall(e.m, DX_FN_WAVE_ACTIVE_BIT_I32, wa, 3u);
          } else if (ri == 8u || ri == 9u) {
            uint8_t op = (ri == 8u) ? 2u : 3u;
            DxVal wa[4] = { dxilConstI32(e.m, DXOP_WAVE_ACTIVE_OP), dxAsF32(&e, v), dxilConstI8(e.m, op), dxilConstI8(e.m, 0u) };
            e.vmap[in->dst] = dxFromF32(&e, dxilCall(e.m, DX_FN_WAVE_ACTIVE_OP_F32, wa, 4u));
          } else {
            dxFail(&e, "PIXEL_REDUCE bad ri=%u", ri);
          }
          break;
        }
        case V2_OP_RODATA_ADDR:
          e.vmap[in->dst] = dxilConstI32(e.m, in->aux0 * 4u);
          break;
        case V2_OP_SMEM_LOAD:
          dxEmitSmemLoad(&e, in, b);
          break;
        case V2_OP_LOAD_WB:
          if (in->nargs >= 2u && dxIsRodataHi(fn, av[1], 0)) {
            e.v_is_rodata_wb[in->dst] = 1u;
            e.vmap[in->dst] = dxGetVal(&e, av[0]);
          } else if (in->nargs >= 2u) {
            e.v_wb_lo[in->dst] = dxGetVal(&e, av[0]);
            e.v_wb_hi[in->dst] = dxGetVal(&e, av[1]);
          } else {
            dxFail(&e, "LOAD_WB bad args");
          }
          break;
        case V2_OP_WB_LOAD:
          dxEmitWbLoad(&e, in);
          break;
        case V2_OP_GLOBAL_LOAD:
          dxEmitGlobalLoad(&e, in, b);
          break;
        case V2_OP_GLOBAL_STORE:
          dxEmitGlobalStore(&e, in, b);
          break;
        case V2_OP_GLOBAL_ATOMIC:
          dxEmitGlobalAtomic(&e, in, b);
          break;
        case V2_OP_LOAD_CB:
        case V2_OP_LOAD_BD:
          if (in->nargs >= 4u) {
            for (unsigned wj = 0; wj < 4u; wj++) e.v_cb_vd[in->dst][wj] = dxGetVal(&e, av[wj]);
          } else {
            dxFail(&e, "LOAD_CB/BD bad args");
          }
          break;
        case V2_OP_RESOLVE_VIEW:
          dxEmitResolveViewDyn(&e, in);
          break;
        case V2_OP_RESOLVE_SAMP:
          dxEmitResolveSampDyn(&e, in);
          break;
        case V2_OP_CB_LOAD:
          dxEmitCbLoad(&e, in);
          break;
        case V2_OP_BD_LOAD:
          dxEmitBdLoad(&e, in, iid, b);
          break;
        case V2_OP_BD_STORE:
          dxEmitBdStore(&e, in, b);
          break;
        case V2_OP_BUF_LOAD:
          dxEmitBufLoad(&e, in, iid, b);
          break;
        case V2_OP_BUF_STORE:
          dxEmitBufStore(&e, in, iid, b);
          break;
        case V2_OP_BUF_ATOMIC:
          dxEmitBufAtomic(&e, in, iid, b);
          break;
        case V2_OP_LDS_OP:
          dxEmitLdsOp(&e, in, b);
          break;
        case V2_OP_IMG_OP:
          if (e.tex_fence && e.tex_fence[iid] && !half) {
            DxVal fa[2] = { dxilConstI32(e.m, DXOP_BARRIER), dxilConstI32(e.m, 2u) };   // a fence, no wait of the group
            dxilCall(e.m, DX_FN_BARRIER, fa, 2u);
          }
          dxEmitImgOp(&e, in, iid, b);
          break;
        case V2_OP_BVH_INTERSECT:
          dxEmitBvhIntersect(&e, in, b);
          break;
        case V2_OP_BARRIER: {
          if (mesh) break; // allocation and exports rendezvous in dxMeshFinish
          uint32_t mode = 8u; // TGSM fence
          if (in->aux0 & 0x100u) {
            // b2OrderedLds orders a guest wave's LDS accesses. Its low bit
            // isn't a UAV flag. Only a split Wave64 spans two SIMD groups.
            if (fn->wave64 && !paired) mode |= 1u;
          } else {
            uint8_t bf = fn->c->hasDivBarrier ? fn->c->opBarUnion : (uint8_t)in->aux0;
            mode |= 1u; // s_barrier synchronizes the group
            int need_uav = 0;
            if (!fn->c->opBarFlags) {
              need_uav = 1;
            } else {
              if ((bf & 8u) && e.has_dev_wr) need_uav = 1;
              if (bf & 2u) {
                if (e.has_rw_tex_alias || e.has_img_atomic || ((bf & 4u) && e.has_tex_waw_bar)) need_uav = 1;
                else if (e.has_dev_wr && (e.has_tex_rd || e.has_tex_wr)) need_uav = 1;
                else if (e.has_raw_rd && e.has_tex_wr) need_uav = 1;
              }
            }
            if (need_uav) { mode |= 2u; e.uav_barrier = 1; } // UAV fence unless proven unnecessary
          }
          DxVal ba[2] = { dxilConstI32(e.m, DXOP_BARRIER), dxilConstI32(e.m, mode) };
          dxilCall(e.m, DX_FN_BARRIER, ba, 2u);
          break;
        }
        case V2_OP_FENCE: {
          uint32_t dev = (in->aux0 & 3u) != 0u;
          uint32_t tex = (in->aux0 & 4u) != 0u;
          int need_dev_f = dev && e.has_sync_ops && (e.has_dev_wr || e.has_coh_mem || e.has_rw_tex_alias || e.has_img_atomic);
          int need_tex_f = tex && e.has_sync_ops && (e.has_tex_wr || e.has_img_atomic);
          if (need_dev_f || need_tex_f) {
            e.own_fence = 1;
            DxVal ba[2] = { dxilConstI32(e.m, DXOP_BARRIER), dxilConstI32(e.m, 2u) }; // UAV global memory/texture fence (no TG sync)
            dxilCall(e.m, DX_FN_BARRIER, ba, 2u);
          }
          break;
        }
        case V2_OP_JUMP:
          if (bk->nsucc < 1u || e.blk_entry[bk->succ[0]] == UINT32_MAX) { dxFail(&e, "bad JUMP succ"); break; }
          dxilBr(e.m, e.blk_entry[bk->succ[0]]);
          terminated = 1;
          break;
        case V2_OP_BRANCH: {
          if (bk->nsucc < 2u || e.blk_entry[bk->succ[0]] == UINT32_MAX || e.blk_entry[bk->succ[1]] == UINT32_MAX) {
            dxFail(&e, "bad BRANCH succ"); break;
          }
          DxVal cond = dxGetVal(&e, own_blk && own_blk[b] ? fn->args[fn->insts[fn->def_inst[av[0]]].arg_off] : av[0]);
          uint32_t tbb = e.blk_entry[in->aux0 ? bk->succ[1] : bk->succ[0]];
          uint32_t fbb = e.blk_entry[in->aux0 ? bk->succ[0] : bk->succ[1]];
          dxilCondBr(e.m, cond, tbb, fbb);
          terminated = 1;
          break;
        }
        case V2_OP_END:
          if (mesh || vertex) dxilBr(e.m, e.ms_exit);
          else if (is_pixel) dxEmitPsEpilogue(&e);
          else dxilRetVoid(e.m);
          terminated = 1;
          break;
        default:
          dxFail(&e, "unsupported V2Kind %u (src_op=%u)", in->kind, in->src_op);
          break;
      }
      // Finish all generated branches for lo before entering hi. Vector
      // effects run twice, each with its own EXEC. Guest fences and control
      // execute once in the shared CFG.
      if (half) dxFlipHalf(&e, &high);
      else if (paired && !e.failed && !terminated && in->kind != V2_OP_BARRIER &&
               in->kind != V2_OP_FENCE && in->kind != V2_OP_SENDMSG) {
        // A scalar step is shared only while it is the same for the whole wave. optDeWaterfall and forwarded first-lane reads
        // leave scalar steps on a lane's own value (the axis a far tree turns about): then each half needs its own.
        if (in->kind == V2_OP_CONST || (in->kind == V2_OP_SALU && (in->uni >= V2_UNI_WAVE || gpuc2DxilShareAll)) ||
            (in->kind == V2_OP_PARAM && in->reg < 256u)) {
          if (gpuc2DxilSharedTap) gpuc2DxilSharedTap(fn, in);
          high.vmap[in->dst] = e.vmap[in->dst];
        } else {
          dxFlipHalf(&e, &high);
          half = 1;
          goto emit_half;
        }
      }
    }
    if (!e.failed && !terminated) {
      dxOnceAt(&e, b);
      if (bk->nsucc == 1u && e.blk_entry[bk->succ[0]] != UINT32_MAX) dxilBr(e.m, e.blk_entry[bk->succ[0]]);
      else if (mesh || vertex) dxilBr(e.m, e.ms_exit);
      else if (is_pixel) dxEmitPsEpilogue(&e);
      else dxilRetVoid(e.m);
    }
  }

  free(own_blk); free(own_any);
  if (seld) { dxSelDiagNote(seld, fn, seld_prev); dxSelDiagDump(seld, fn); free(seld); seld = NULL; }
  // 5. Patch all PHI incoming edges using final blk_exit[pred]!
  for (uint32_t ri = 0; ri < fn->nrpo && !e.failed; ri++) {
    uint32_t b = fn->rpo[ri];
    const V2Block *bk = &fn->blocks[b];
    for (uint32_t pi = 0; pi < bk->nphi; pi++) {
      uint32_t iid = bk->phis[pi];
      if (skip_inst[iid]) continue;
      const V2Inst *in = &fn->insts[iid];
      DxVal phi = e.vmap[in->dst];
      for (uint32_t j = 0; j < in->nargs; j++) {
        uint32_t pb = fn->phi_blks[in->arg_off + j];
        if (pb >= fn->nblock || e.blk_exit[pb] == UINT32_MAX) continue;
        DxVal iv = dxGetVal(&e, fn->args[in->arg_off + j]);
        dxilPhiAdd(e.m, phi, iv, e.blk_exit[pb]);
        if (paired) {
          dxFlipHalf(&e, &high);
          dxilPhiAdd(e.m, e.vmap[in->dst], dxGetVal(&e, fn->args[in->arg_off + j]), e.blk_exit[pb]);
          dxFlipHalf(&e, &high);
        }
      }
    }
  }

  // Patch dynamic slot PHIs (may emit user_cb loads into prologue_bb, so done before terminating prologue_bb)
  for (uint32_t si = 0; si < e.n_slot_phis && !e.failed; si++) {
    // A polymorphic load/store carries the class on exactly the same
    // incoming edge as the heap index. A raw or unproved arm still reads
    // the runtime class. Fixed-type dynamic samples lack that second PHI.
    if (vp && vp->specialize == VARIANT_MSC_SLOT_CLASSES &&
        (p->stage != GPU_COMPUTE || e.slot_phis[si].vcls_phi == DX_VAL_NONE)) {
      dxFail(&e, "unsupported class slot PHI"); break;
    }
    const V2Inst *ph = &fn->insts[e.slot_phis[si].v2_phi_inst];
    for (uint32_t j = 0; j < ph->nargs; j++) {
      uint32_t pb = fn->phi_blks[ph->arg_off + j];
      if (pb >= fn->nblock || e.blk_exit[pb] == UINT32_MAX) continue;
      uint16_t kuw = 0xffffu; uint32_t kboff = 0u;
      uint32_t bp_s = dxFindBpSlotOrRawForSmem(&e, fn->args[ph->arg_off + j], BIND_OP_VIEW, &kuw, &kboff);
      uint32_t hidx = dxAllocResIdxEx(&e, (uint16_t)bp_s, kuw, kboff, e.slot_phis[si].bind_kind, e.slot_phis[si].dim, e.slot_phis[si].comp_cls);
      if (hidx == UINT32_MAX) break;
      dxilPhiAdd(e.m, e.slot_phis[si].phi_val, dxilConstI32(e.m, hidx), e.blk_exit[pb]);
      if (e.slot_phis[si].vcls_phi != DX_VAL_NONE) {
        DxVal cv = (e.abi->res_heap[hidx].comp_ty == 3u)
                   ? dxGetUserWord(&e, 256u + hidx)
                   : dxilConstI32(e.m, e.abi->res_heap[hidx].comp_ty);
        dxilPhiAdd(e.m, e.slot_phis[si].vcls_phi, cv, e.blk_exit[pb]);
      }
    }
  }

  // Finish prologue_bb -> blk_entry[rpo[0]]
  if (!e.failed) {
    if (vertex) dxVertexFinish(&e);
    if (mesh) {
      dxMeshFinish(&e, paired ? &high : NULL);
      dxilSetBlock(e.m, e.prologue_bb);
      dxilBr(e.m, grid);
    }
    dxilSetBlock(e.m, entry);
    dxilBr(e.m, e.blk_entry[fn->rpo[0]]);
  }

  if (e.failed) goto cleanup;

  if (e.uses_global_write) local_abi.flags |= DXIL_ABI_F_GLOBAL_WRITE;
  else if (local_abi.flags & DXIL_ABI_F_GLOBAL_HEAP) local_abi.flags |= DXIL_ABI_F_GLOBAL_RO_PROVEN;
  if (e.uses_global_tex_read) local_abi.flags |= DXIL_ABI_F_GLOBAL_TEX_READ;

  if (vp && vp->specialize == VARIANT_MSC_SLOT_CLASSES) {
    if (local_abi.flags & ~(DXIL_ABI_CLASS_BASE_FLAGS | DXIL_ABI_F_MIN_BUF_SIZE)) {
      dxFail(&e, "unsupported class variant flags"); goto cleanup;
    }
    local_abi.flags |= DXIL_ABI_F_SLOT_CLASSES;
  }

  for (unsigned k = 0; k < e.ms_ngates; ++k) {
    if (!dxilMeshGate(e.m, e.ms_gates[k], (p->flags & GPU_F_ALONE) != 0u && one_lane)) {
      dxFail(&e, "mesh exchange schedule %u/%u", k, e.ms_ngates); goto cleanup;
    }
  }
  if (paired && !mesh && fn->uses_barriers && !dxGroupLoops(fn)) {
    const uint32_t blocks = dxilBlocks(e.m);
    if (!dxilConvergeRetiredWaves(e.m) &&
        !((dxLean() & LEAN_ROUNDS) && dxilBlocks(e.m) == blocks && dxilCountRetiredWaves(e.m, entry, flat_n / 32u, (p->lds_bytes + 3u) / 4u))) {
      dxFail(&e, "paired non-linear barrier"); goto cleanup;
    }
  }

  if (e.nask) {
    // The pairs lie behind all that is in use by now: the program's own group memory, questions for one lane's value, the words of dxilCountRetiredWaves.
    const uint32_t all = dxilLdsWords(e.m);
    uint32_t twice = 0;
    if (!dxilAskOnce(e.m, e.asks, e.nask, all, &twice)) { dxFail(&e, "questions of the wave"); goto cleanup; }
    if (getenv("XNATIVE_ALONE_TELL")) fprintf(stderr, "[TURNS] %u questions, %u meet twice, group memory %u to %u words\n", e.nask, twice, all, dxilLdsWords(e.m));
  }

  // 6. Serialize DXIL SM 6.6 -> DXBC and compile through Apple MSC 4.0.4!
  {
    uint8_t *dxbc = NULL;
    size_t dxbc_len = 0;
    (void)dxilLocalCse(e.m, NULL);   // R86-47b: per-block value numbering (allocation failure leaves the module as is)
    if (is_pixel && ((p->flags & GPU_F_HALF_PAIRS) || getenv("XNATIVE_HALVES"))) {   // XNATIVE_HALVES (measurements): 1 in any pixel program, 2 also tells how many
      const int n = dxilSplitHalves(e.m); if (getenv("XNATIVE_HALVES") && atoi(getenv("XNATIVE_HALVES")) > 1) fprintf(stderr, "[HALVES] %d\n", n);
    }
    int rc = dxilSerialize(e.m, &dxbc, &dxbc_len);
    if (rc != 0) { dxFail(&e, "dxilSerialize failed %d", rc); goto cleanup; }
    if (gpuc2DxilBlobTap && gpuc2DxilBlobTap(dxbc, dxbc_len)) { free(dxbc); dxFail(&e, "blob tap"); goto cleanup; }

    uint8_t needs_draw_params = 0;
    MscCompileOpts opts = {
      .gpu_family = 1010u, // IRGPUFamilyApple10 (M5 Pro)
      .compat_flags = (1ull << 9), // DisableNanInfOpt (targeted bounds enforced explicitly in DXIL + msc_bind_stage)
      .validate_dxil = 1u,
      .has_sampler_heap = (is_pixel || local_abi.n_samp_heap > 0u || e.has_dyn_samp) ? 1u : 0u,
      .has_root_cbv = e.uses_global_heap ? 1u : 0u,
      .needs_draw_params = &needs_draw_params,
      .stage = vertex ? DX_STAGE_VS : mesh ? DX_STAGE_MS : is_pixel ? DX_STAGE_PS : DX_STAGE_CS,
      .threads = flat_n, .verts = p->mesh_vertices, .prims = p->mesh_primitives, .topology = p->mesh_topology,
      .int_rt_mask = e.ps_int_rt_mask,
      .dual_source_blend = (uint8_t)(is_pixel && fn->c->dualSourceBlend && ((fn->exported_mask & 3u) == 3u)),
      .writes_depth = (uint8_t)(is_pixel && fn->depth_out),
    };
    char mwhy[160] = "";
    // The last point before Apple's library and the first after it (xn_between.h). Inside mscCompileDxil nothing can
    // be let in: the library may hold state of its own for the length of the call. Before and after, it holds none of
    // this translation: every IR object is made and destroyed inside that one call.
    xnBetween(XN_BETWEEN_BEFORE_CONVERTER);
    rc = mscCompileDxil(dxbc, dxbc_len, &opts, out_mlib, out_mlib_len, mwhy);
    xnBetween(XN_BETWEEN_AFTER_CONVERTER);
    free(dxbc);
    if (needs_draw_params) local_abi.flags |= DXIL_ABI_F_NEEDS_DRAW_PARAMS;
    if (!rc && mesh) {
      // Apple's tools finish the mesh library as child processes (0.2 s measured), and neither the converter nor
      // anything two translations share is needed. The library is in *out_mlib, which only this translation has until it returns,
      // and in a temporary folder of its own. So the stretch is marked, and the lock may be given up for it
      // (xn_between.h); the translator goes on only after the second call has returned.
      xnBetween(XN_BETWEEN_OUTSIDE_BEGIN);
      const int finished = gpuFinalizeMeshLibrary(out_mlib, out_mlib_len);
      xnBetween(XN_BETWEEN_OUTSIDE_END);
      if (!finished) {
        free(*out_mlib); *out_mlib = NULL; *out_mlib_len = 0;
        dxFail(&e, "mesh output metadata"); goto cleanup;
      }
    }
    if (rc != 0) { dxFail(&e, "%s", mwhy); goto cleanup; }
    if (is_pixel && gpuOnlyMark(fn->c)) gpuConstReads(out_mlib, out_mlib_len, 0);
    // No atomic operation, no coherent access, no fence of its own: nothing here reads what another group writes, so the barrier is needed within the group only.
    if (p->stage == GPU_COMPUTE && (p->flags & GPU_F_PROVEN) && e.uav_barrier && !e.own_fence && !e.has_coh_mem && !e.has_img_atomic) (void)gpuNearBarrier(out_mlib, out_mlib_len);
    if (!vertex && !mesh && !is_pixel && (p->forms & (SHADER_FORM_CUT | SHADER_FORM_CONST))) {   // outside the lock, as the mesh step above
      uint8_t kinds[DXIL_MAX_RES_HEAP] = {0};
      uint32_t nkinds = p->forms & SHADER_FORM_CONST && !fn->c->coherent ? local_abi.n_res_heap : 0u;
      for (uint32_t i = 0; i < fn->ninst; i++) if (!(fn->insts[i].flags & V2_F_DEAD) && fn->insts[i].kind == V2_OP_SMEM_LOAD && (fn->insts[i].flags & V2_F_COHERENT)) nkinds = 0u;
      for (uint32_t i = 0; i < nkinds; i++) { const uint8_t k = local_abi.res_heap[i].kind; kinds[i] = k == DX_BIND_CB || k == DX_BIND_CB_RAW || k == DX_BIND_USER_CB; }
      xnBetween(XN_BETWEEN_OUTSIDE_BEGIN);
      (void)gpuReworkLibrary(out_mlib, out_mlib_len, (p->forms & SHADER_FORM_CUT) != 0u, kinds, nkinds);
      xnBetween(XN_BETWEEN_OUTSIDE_END);
    }
  }

  if (abi_out) *abi_out = local_abi;

cleanup:
  free(e.asks);
  if (e.failed && why) snprintf(why, 160, "%s", e.why);
  dxilModFree(e.m);
  free(high.vmap);
  free(high.mres_idx);
  free(high.inst_carry);
  free(high.v_wb_lo);
  free(high.v_wb_hi);
  free(high.v_cb_vd);
  free(high.v_view_cls);
  free(e.blk_entry);
  free(e.blk_exit);
  free(e.vmap);
  free(e.v_bp_slot);
  free(e.v_raw_uw);
  free(e.v_raw_off);
  free(e.v_phi_inst);
  free(e.v_is_csamp);
  free(e.mres);
  free(e.mres_idx);
  free(e.inst_bp_slot);
  free(e.inst_raw_uw);
  free(e.inst_raw_off);
  free(e.inst_carry);
  free(e.v_is_rodata_wb);
  free(e.slot_comp_cls); free(e.slot_agree); free(e.inst_agree);
  free(e.inst_comp_cls);
  free(e.v_wb_lo);
  free(e.v_wb_hi);
  free(e.v_cb_vd);
  free(e.v_view_cls);
  free(e.bp_uav_buf);
  free(skip_inst);
  free(e.tex_fence);
  return e.failed ? GPU2_FALLBACK : GPU2_OK;
}

int gpuc2EmitDxil(const V2Func *fn, const BindPlan *bp, const VariantProof *vp,
                  uint8_t **out_mlib, size_t *out_mlib_len,
                  DxilAbi *abi_out, char why[160]) {
  return gpuc2EmitDxilEx(fn, bp, vp, NULL, out_mlib, out_mlib_len, abi_out, why);
}
