// dxil_abi.h: Pure POD ABI description for Rank 2B DXIL SM 6.6 -> Apple MSC 4.0.4 compute pipelines.
#ifndef XNATIVE_GPUC_DXIL_ABI_H
#define XNATIVE_GPUC_DXIL_ABI_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
  DX_BIND_CB = 0,     // BindPlan CB slot -> gpuVA = address, metadata = byte_length
  DX_BIND_SRV,        // BindPlan VIEW slot -> textureViewID = read_id, metadata = 0
  DX_BIND_UAV,        // BindPlan VIEW slot -> textureViewID = write_id, metadata = 0
  DX_BIND_RAW_SRV,    // BindPlan BUF slot -> gpuVA = address, metadata = byte_length
  DX_BIND_RAW_UAV,    // BindPlan BUF slot -> gpuVA = address, metadata = byte_length
  DX_BIND_TYPED_SRV,  // BindPlan BUF slot -> raw buffer + format mode (buffer_load_format_*)
  DX_BIND_TYPED_UAV,  // BindPlan BUF slot -> raw buffer + format mode (buffer_store_format_*)
  DX_BIND_USER_CB,    // Synthetic env.user + group_base + strides CB
  DX_BIND_MESH_GRID, // Synthetic read-only indirect mesh grid (bounded to 12 bytes)
  DX_BIND_VS_BASES,  // Two adjacent base fields from the actual draw arguments
  DX_BIND_CB_RAW,    // BindPlan CB slot bound as DXRK_RAWBUF for vectorized dynamic-offset loads
};

// For typed buffers dim=1..4 is the D16 component count. The CB word
// contains the checked element count and conversion from guest memory.
enum {
  DX_D16_PACKED, DX_D16_R16, DX_D16_UINT, DX_D16_SINT,
  DX_D16_SHIFT = 30, DX_D16_COUNT_MASK = (1u << DX_D16_SHIFT) - 1u
};
// A typed buffer whose format is fixed in the shader (DxilResEntry.atomic_u32, 0: open): the mode + 1 for whole values (dim 0), DX_TB_D16 + the DX_D16_ class + 1 for 16-bit parts (dim 1..4). The number
// of elements stays open. dxTypedFixed: is it fixed; dxTypedMiss: does what is bound (its mode word and its size, 0: nothing there, every read gives 0) contradict it.
enum { DX_TB_D16 = 32 };
static inline int dxTypedFixed(uint8_t dim, uint8_t fixed) { return dim ? dim <= 4u && fixed > DX_TB_D16 && fixed <= DX_TB_D16 + 4u : fixed >= 1u && fixed <= 31u; }
static inline int dxTypedMiss(uint8_t dim, uint8_t fixed, uint32_t mode, uint32_t size) {
  return dxTypedFixed(dim, fixed) && size && (dim ? DX_TB_D16 + (mode >> DX_D16_SHIFT) : mode) + 1u != fixed;
}

// DxilResEntry.atomic_u32 values for DX_BIND_UAV.
enum { DX_ATOM_U32 = 1u, DX_ATOM_U64 = 2u, DX_ATOM_U32_ONLY = 3u };
// DxilResEntry.atomic_u32 values for DX_BIND_SRV (when DXIL_ABI_F_SLOT_CLASSES is set).
enum { DX_SRV_NORM_UNORM = 1u, DX_SRV_NORM_SNORM = 2u };
// DxilResEntry.min_bytes of a DX_BIND_SRV / DX_BIND_UAV without a plan slot (SLOT_CLASSES): comp_ty comes from a fact and must hold at the bind.
enum { DX_VIEW_BY_FACT = 1u };

enum {
  DX_SBIND_CONST = 0, // Static/constant S# words w[0..3], cmp
  DX_SBIND_SLOT,      // BindPlan SAMPLER slot
};

typedef struct {
  uint16_t bp_slot;   // BindPlan slot index (0xffff for DX_BIND_USER_CB, 0xfffe for raw uw/off)
  uint16_t user_word; // Guest user[] root word (valid when bp_slot == 0xfffe)
  uint32_t first_byte;// Guest descriptor byte offset from user[user_word]
  uint8_t  kind;      // DX_BIND_*
  uint8_t  dim;       // AMD image dim (0=1D,1=2D,2=3D,3=CubeA,4=1DA,5=2DA)
  uint8_t  comp_ty;   // 0=F32, 1=U32, 2=I32, 3=runtime class for images
  uint8_t  atomic_u32; // DX_BIND_UAV: 1 = atomic-capable R32Uint, DX_ATOM_U64 (2) = R86-26 RWTexture2D<uint64_t>,
                       //   DX_ATOM_U32_ONLY (3) = R86-69 is_null-guarded 32-bit atomic only (null binds ID 0).
                       // DX_BIND_SRV (SLOT_CLASSES): DX_SRV_NORM_UNORM (1) / DX_SRV_NORM_SNORM (2) / 0 = any.
                       // DX_BIND_TYPED_SRV/UAV (dim==0): spec_mode+1 (0=dynamic); dim 1..4: DX_TB_D16 + class + 1 (dxTypedFixed).
  uint32_t min_bytes; // R86-69: proven min byte length (>0 => elided static bounds checks; verified at bind)
} DxilResEntry;

typedef struct {
  uint8_t  kind;      // DX_SBIND_*
  uint8_t  cmp;       // 1 if comparison sampler
  uint16_t bp_slot;   // BindPlan slot index (for DX_SBIND_SLOT)
  uint32_t w[4];      // Raw AMD S# descriptor words (for DX_SBIND_CONST)
} DxilSampEntry;

#define DXIL_MAX_RES_HEAP  256u
#define DXIL_MAX_SAMP_HEAP 64u

enum {
  DXIL_ABI_F_BUF_SIZES    = 1u << 6, // User CB carries per-res_heap buffer sizes/counts at uw[512 + ridx]
  DXIL_ABI_F_VERTEX_FETCH = 1u << 5, // Original draw bases for guest fetch
  DXIL_ABI_F_NEEDS_DRAW_PARAMS = 1u << 4, // MSC vertex arguments at buffers 4 and 5
  DXIL_ABI_F_SLOT_CLASSES = 1u << 3, // Guard fixed view classes against nulls and class drift.
  DXIL_ABI_F_GLOBAL_HEAP = 1u << 0, // Uses RootCB0 (b0,space1) + global d->mscViews/d->mscSamplers heaps
  DXIL_ABI_F_HAS_1D_OP   = 1u << 1, // Shader executes any 1D/1DArray MIMG op (needs 1D->2D mirror sync)
  DXIL_ABI_F_HAS_1D_UAV  = 1u << 2, // Shader writes a 1D/1DArray MIMG UAV (image_store/image_atomic)
  // R86-20b-1: exec must never bind this stage on MSC; the ABI exists only so LS can enumerate its static UAV rows.
  // Not a class-variant base flag. Since R86-26 the emitter no longer sets it (64-bit image atomics are native
  // DX_ATOM_U64 UAVs); exec still honours it.
  DXIL_ABI_F_LEGACY_ONLY = 1u << 7,
  // R86-69: split GLOBAL_HEAP read-only vs global writes / bindless texture reads + static min_bytes guard.
  DXIL_ABI_F_GLOBAL_WRITE     = 1u << 8,  // GLOBAL_HEAP shader executes a live dynamic/global store or atomic
  DXIL_ABI_F_GLOBAL_TEX_READ  = 1u << 9,  // GLOBAL_HEAP shader resolves a live dynamic/bindless texture view
  DXIL_ABI_F_MIN_BUF_SIZE     = 1u << 10, // Specialized .st.classes variant elided static CB/BUF bounds via min_bytes
  DXIL_ABI_F_GLOBAL_RO_PROVEN = 1u << 11, // Fail-closed positive proof: GLOBAL_HEAP shader has NO live dynamic/global writes

  // Flags that a generic stage may carry into a slot-class variant.
  DXIL_ABI_CLASS_BASE_FLAGS = DXIL_ABI_F_GLOBAL_HEAP | DXIL_ABI_F_HAS_1D_OP | DXIL_ABI_F_HAS_1D_UAV |
                              DXIL_ABI_F_NEEDS_DRAW_PARAMS | DXIL_ABI_F_VERTEX_FETCH | DXIL_ABI_F_BUF_SIZES |
                              DXIL_ABI_F_GLOBAL_WRITE | DXIL_ABI_F_GLOBAL_TEX_READ | DXIL_ABI_F_GLOBAL_RO_PROVEN,
};

// Fail-closed global write predicate: any GLOBAL_HEAP ABI without positive DXIL_ABI_F_GLOBAL_RO_PROVEN proof
// (or with DXIL_ABI_F_GLOBAL_WRITE set) is treated as potentially writing global memory.
static inline int xn_abi_global_may_write(uint32_t flags) {
  if (flags & DXIL_ABI_F_GLOBAL_WRITE) return 1;
  if ((flags & DXIL_ABI_F_GLOBAL_HEAP) && !(flags & DXIL_ABI_F_GLOBAL_RO_PROVEN)) return 1;
  return 0;
}

typedef struct {
  uint32_t      n_res_heap;
  DxilResEntry  res_heap[DXIL_MAX_RES_HEAP];
  uint32_t      n_samp_heap;
  DxilSampEntry samp_heap[DXIL_MAX_SAMP_HEAP];
  uint32_t      user_cb_slot; // UINT32_MAX if unused (or RootCB0 when GLOBAL_HEAP)
  uint32_t      gx, gy, gz;
  uint32_t      flags;        // DXIL_ABI_F_*
} DxilAbi;

#ifdef __cplusplus
}
#endif

#endif
