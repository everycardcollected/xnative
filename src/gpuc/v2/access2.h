// access2.h: Rank 1 binding-time native resource specialization — symbolic access recovery
// and shared C/Metal ABI layout for NativeSlot (32 B) and NativeRoot (48 B).
#ifndef XNATIVE_GPUC_V2_ACCESS2_H
#define XNATIVE_GPUC_V2_ACCESS2_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

// ---- Shared C / Metal 4 ABI (fixed-width little-endian) ----

enum {
  NATIVE_SLOT_F_VALID    = 1u << 0, // Slot resolved cleanly at bind/submit time
  NATIVE_SLOT_F_NULL     = 1u << 1, // Provably empty/null descriptor
  NATIVE_SLOT_F_READABLE = 1u << 2, // SRV / CB / readable buffer
  NATIVE_SLOT_F_WRITABLE = 1u << 3, // UAV / writable buffer or image
  NATIVE_SLOT_F_LINEAR   = 1u << 4, // Linear raw/structured buffer (stride/oob certified)
  NATIVE_SLOT_F_FLOAT2D  = 1u << 5, // Certified float 2D texture (vcls == 0)
  NATIVE_SLOT_F_COMPARE  = 1u << 6, // Sampler supports comparison
  NATIVE_SLOT_KIND_SHIFT = 8u,      // Bits 8..11: BindOpClass
  NATIVE_SLOT_VCLS_SHIFT = 12u,     // Bits 12..15: texture class (0=float, 1=uint, 2=sint, ...)
};

typedef struct {
  uint64_t address_or_read_id;  // Native GPU VA (CB/buf) or MTLResourceID (SRV / normal sampler)
  uint64_t write_or_compare_id; // 0 (CB/buf) or MTLResourceID (UAV / compare sampler)
  uint32_t byte_length;         // Byte length (CB/buf) or ViewRow word1 (texture)
  uint32_t stride_format;       // Packed stride/format/oob (buf) or ViewRow word3 (texture)
  uint32_t flags;               // NATIVE_SLOT_F_*
  uint32_t generation;          // ViewRow/SamplerRow generation or heap slot version
} NativeSlot;

typedef struct {
  uint64_t slot_gpu;       // GPU VA of NativeSlot[slot_count]
  uint64_t cb_gpu;         // GPU VA of packed native CB array (optional fast table)
  uint64_t texture_id_gpu; // GPU VA of flat uint64 MTLResourceID array (optional hot path)
  uint64_t sampler_id_gpu; // GPU VA of flat uint64 sampler ID array (optional hot path)
  uint32_t slot_count;     // Entry count of slot_gpu[]
  uint32_t variant_id;     // Fact-specialized variant ID (0 = general)
  uint32_t epoch_lo;       // Monotonic binding epoch low 32 bits
  uint32_t epoch_hi;       // Monotonic binding epoch high 32 bits
} NativeRoot;

_Static_assert(sizeof(NativeSlot) == 32u, "NativeSlot must be 32 bytes");
_Static_assert(offsetof(NativeSlot, address_or_read_id) == 0u, "NativeSlot.address_or_read_id offset");
_Static_assert(offsetof(NativeSlot, write_or_compare_id) == 8u, "NativeSlot.write_or_compare_id offset");
_Static_assert(offsetof(NativeSlot, byte_length) == 16u, "NativeSlot.byte_length offset");
_Static_assert(offsetof(NativeSlot, stride_format) == 20u, "NativeSlot.stride_format offset");
_Static_assert(offsetof(NativeSlot, flags) == 24u, "NativeSlot.flags offset");
_Static_assert(offsetof(NativeSlot, generation) == 28u, "NativeSlot.generation offset");
_Static_assert(sizeof(NativeRoot) == 48u, "NativeRoot must be 48 bytes");
_Static_assert(offsetof(NativeRoot, slot_gpu) == 0u, "NativeRoot.slot_gpu offset");
_Static_assert(offsetof(NativeRoot, cb_gpu) == 8u, "NativeRoot.cb_gpu offset");
_Static_assert(offsetof(NativeRoot, texture_id_gpu) == 16u, "NativeRoot.texture_id_gpu offset");
_Static_assert(offsetof(NativeRoot, sampler_id_gpu) == 24u, "NativeRoot.sampler_id_gpu offset");
_Static_assert(offsetof(NativeRoot, slot_count) == 32u, "NativeRoot.slot_count offset");
_Static_assert(offsetof(NativeRoot, variant_id) == 36u, "NativeRoot.variant_id offset");
_Static_assert(offsetof(NativeRoot, epoch_lo) == 40u, "NativeRoot.epoch_lo offset");
_Static_assert(offsetof(NativeRoot, epoch_hi) == 44u, "NativeRoot.epoch_hi offset");

// ---- Symbolic Access Program (Phase 1) ----

typedef enum {
  BIND_SPACE_RESOURCE = 0, // 32-bit resource descriptor heap (env.addr_hi[0])
  BIND_SPACE_SAMPLER  = 1, // 32-bit sampler descriptor heap (env.addr_hi[1])
  BIND_SPACE_RAW64    = 2, // Direct 64-bit VA pair in user[k..k+1]
  BIND_SPACE_USER     = 3, // Inline root descriptor words directly in user[k..]
  BIND_SPACE_CONST    = 4, // Compile-time constant / .rodata static sampler descriptor
  BIND_SPACE_UNKNOWN  = 5,
} BindSpace;

typedef enum {
  BIND_OP_UNKNOWN = 0,
  BIND_OP_CB      = 1, // 4-word constant buffer V# (V2_OP_LOAD_CB / s_buffer_load)
  BIND_OP_VIEW    = 2, // 8-word texture T# (V2_OP_RESOLVE_VIEW / image_*)
  BIND_OP_SAMPLER = 3, // 4-word sampler S# (V2_OP_RESOLVE_SAMP)
  BIND_OP_BUFFER  = 4, // 4-word buffer V# (V2_OP_LOAD_BD / BUF_*)
  BIND_OP_SMEM    = 5, // Direct scalar load from descriptor/root memory
  BIND_OP_GLOBAL  = 6, // 64-bit global/flat/WinBase access
} BindOpClass;

typedef enum {
  BIND_FMT_ANY       = 0,
  BIND_FMT_IMG_1D    = 1,
  BIND_FMT_IMG_2D    = 2,
  BIND_FMT_IMG_3D    = 3,
  BIND_FMT_IMG_CUBE  = 4,
  BIND_FMT_IMG_1DA   = 5,
  BIND_FMT_IMG_2DA   = 6,
  BIND_FMT_IMG_2DMS  = 7,
  BIND_FMT_IMG_2DMSA = 8,
  BIND_FMT_BUF_RAW   = 16,
  BIND_FMT_BUF_TYPED = 17,
  BIND_FMT_SAMP_NORM = 24,
  BIND_FMT_SAMP_CMP  = 25,
} BindFmtClass;

enum {
  BIND_F_READ       = 1u << 0,
  BIND_F_WRITE      = 1u << 1,
  BIND_F_ATOMIC     = 1u << 2,
  BIND_F_COHERENT   = 1u << 3,
  BIND_F_UNIFORM    = 1u << 4,  // Uniform across SIMD32/wave
  BIND_F_STATIC     = 1u << 5,  // Exact (user_word, first_byte, last_exclusive) known statically
  BIND_F_DYNAMIC    = 1u << 6,  // Affine base + dyn_idx * stride
  BIND_F_BOUNDED    = 1u << 7,  // Dynamic index has static upper bound
  BIND_F_ESCAPED    = 1u << 8,  // Unknown/escaped root or potential 32-bit wrap
  BIND_F_DERIVATIVE = 1u << 9,  // Implicit-LOD sample or image_get_lod
  BIND_F_FEEDBACK   = 1u << 10, // TFE / LWE feedback write
  BIND_F_NEED_CLS   = 1u << 11, // Texture op needs runtime class (load/store/gather/d16 resinfo)
  BIND_F_PURE_DESC  = 1u << 12, // Originating descriptor SMEM words only feed resource ops
  BIND_F_D16        = 1u << 13, // 16-bit texture data path
  BIND_F_CONST_CB   = 1u << 14, // Safe for constant address space (non-coherent, immutable)
  BIND_F_ATOMIC64   = 1u << 15, // 64-bit image atomic (V2_IMG_ATOM64: RG32Uint ulong atomic_max/min, legacy MSL only)
};

typedef struct {
  uint16_t user_word;      // Root user dword index (0..103; 0xffff if unknown)
  uint16_t space;          // BindSpace
  uint32_t first_byte;     // First byte offset from user[user_word]
  uint32_t last_exclusive; // Exclusive end byte offset (first_byte + bytes for static)
  uint32_t stride;         // Dynamic element stride in bytes (0 if static)
  uint16_t opcode_class;   // BindOpClass
  uint16_t format_class;   // BindFmtClass
  uint32_t flags;          // BIND_F_*
  uint32_t slot;           // Assigned logical NativeSlot index (UINT32_MAX if not statically slotted)
  uint32_t effect_id;      // Originating V2Inst index
  uint32_t max_access_end; // CB: max statically known byte end (0xffffffff if dynamic); dyn: bound count
  uint32_t use_count;      // Count of consumer ops (CB_LOAD / IMG_OP / BD_LOAD / etc.)
} BindUse;

enum {
  BIND_PLAN_F_HAS_DERIV    = 1u << 0,
  BIND_PLAN_F_HAS_ATOMIC   = 1u << 1,
  BIND_PLAN_F_HAS_FEEDBACK = 1u << 2,
  BIND_PLAN_F_HAS_UAV_WR   = 1u << 3,
  BIND_PLAN_F_HAS_LDS      = 1u << 4,
  BIND_PLAN_F_HAS_BARRIER  = 1u << 5,
  BIND_PLAN_F_HAS_BVH      = 1u << 6,
  BIND_PLAN_F_HAS_COHERENT = 1u << 7,
  BIND_PLAN_F_HAS_ESCAPED  = 1u << 8,
  BIND_PLAN_F_ALL_STATIC   = 1u << 9,
  BIND_PLAN_F_HAS_SCRATCH  = 1u << 10,
  BIND_PLAN_F_WAVE64       = 1u << 11,
  BIND_PLAN_F_DUAL         = 1u << 12,
  BIND_PLAN_F_TG64         = 1u << 13,
  BIND_PLAN_F_HAS_ATOMIC64 = 1u << 14, // Any V2_IMG_ATOM64 image atomic (R86-20b-1)
};

#define BIND_PLAN_MAX_ROOTS 16u

typedef struct {
  uint16_t user_word;
  uint16_t space;
  uint32_t min_byte;
  uint32_t max_byte_excl;
  uint32_t flags; // BIND_F_STATIC | BIND_F_DYNAMIC | BIND_F_ESCAPED
  uint16_t n_static;
  uint16_t n_dynamic;
} BindRootSummary;

typedef struct {
  BindUse         *uses;
  uint32_t         nuses;
  uint32_t         cap_uses;
  BindRootSummary  roots[BIND_PLAN_MAX_ROOTS];
  uint32_t         nroots;
  uint32_t         nslots; // Distinct logical static NativeSlot count
  uint32_t         n_static_cb;
  uint32_t         n_static_view;
  uint32_t         n_static_samp;
  uint32_t         n_static_buf;
  uint32_t         n_static_smem;
  uint32_t         n_dynamic;
  uint32_t         n_escaped;
  uint32_t         plan_flags; // BIND_PLAN_F_*
  uint32_t         user_words;
  uint8_t          plan_digest[32];
  uint64_t         plan_hash64;
  // R86-24b (L2): positive-only proof, 1 = every live image_store / image_atomic writes through a view operand that is
  // a V2_OP_RESOLVE_VIEW whose BindUse is BIND_F_STATIC (not DYNAMIC / ESCAPED) with an assigned slot; 0 = unknown.
  // Vacuously 1 with no image store. NOT in plan_flags and NOT hashed (the bind plan digest is unchanged). Consumers
  // must also require the slot table to be extracted whole (gpuc2BindPlanExtractSlots == nslots).
  uint32_t         img_wr_static;
} BindPlan;

// ---- Phase 3/4: Fact-Keyed Specialization Contract (never keyed on raw addresses/handles!) ----

#define VARIANT_MAX_SLOTS  256u
#define VARIANT_MAX_TB     64u
#define VARIANT_MAX_MINBUF 64u
#define VARIANT_MSC_SLOT_CLASSES 2u // specialize using BindPlan view slots & typed-buffer modes

typedef struct {
  uint16_t bp_slot;    // BindPlan slot index (0xfffe for raw static uw/off)
  uint16_t user_word;  // Guest user[] root word (when bp_slot == 0xfffe)
  uint32_t first_byte; // Guest descriptor byte offset (when bp_slot == 0xfffe)
  uint8_t  mode;       // 0=none, 1..31=exact mode+1, 0xfe=seen empty/null, 0xff=polymorphic conflict
  uint8_t  pad[3];
} VariantTbSpec;
// A tb_specs entry with this bp_slot is no typed buffer but a texture whose descriptor the shader loads from user_word, first_byte without a plan
// slot (bp_slot 0xfffe in the ABI): mode = kind of number + 1 (1 float, 2 uint, 3 sint). An empty texture counts as float, which is how it is read.
#define V2_RAW_VIEW 0xfffdu

typedef struct {
  uint16_t bp_slot;    // BindPlan slot index (0xfffe for raw static uw/off)
  uint16_t user_word;  // Guest user[] root word (when bp_slot == 0xfffe)
  uint32_t first_byte; // Guest descriptor byte offset (when bp_slot == 0xfffe)
  uint32_t min_bytes;  // Observed minimum byte length across dispatches (0 = none/zero observed)
} VariantMinBuf;

typedef struct {
  uint32_t enabled;             // 0 = legacy buffer(0) only, 1 = bound buffer(1) NativeRoot
  uint32_t specialize;          // 0 = general bound variant, 1 = specialize on proven fact masks below
  uint64_t null_mask[4];        // Bit s=1: slot s is provably empty/null
  uint64_t nonnull_mask[4];     // Bit s=1: slot s is provably valid & non-null
  uint64_t float_view_mask[4];  // Bit s=1: VIEW slot s is provably vcls == 0 (float)
  uint64_t uint_view_mask[4];   // Bit s=1: VIEW slot s is provably vcls == 1 (uint)
  uint64_t sint_view_mask[4];   // Bit s=1: VIEW slot s is provably vcls == 2 (sint)
  uint64_t linear_buf_mask[4];  // Bit s=1: BUF slot s is provably linear fast path
  uint64_t unorm_view_mask[4];  // R86-69: Bit s=1: VIEW slot s is provably UNORM ([0.0f, 1.0f])
  uint64_t snorm_view_mask[4];  // R86-69: Bit s=1: VIEW slot s is provably SNORM ([-1.0f, 1.0f])
  uint64_t msc_float_mask;      // Bit i=1: DXIL res_heap[i] observed vcls == 0 (float)
  uint64_t msc_uint_mask;       // Bit i=1: DXIL res_heap[i] observed vcls == 1 (uint)
  uint64_t msc_sint_mask;       // Bit i=1: DXIL res_heap[i] observed vcls == 2 (sint)
  uint32_t n_tb_specs;          // Count of typed-buffer format observations/specializations
  VariantTbSpec tb_specs[VARIANT_MAX_TB];
  uint32_t n_min_bufs;          // R86-69: Count of CB/BUF minimum byte-length observations
  VariantMinBuf min_bufs[VARIANT_MAX_MINBUF];
  uint32_t guess;               // SLOT_CLASSES: where no fact stands above, the converter takes what the shader's own code suggests (V2_GUESS_*); the bind checks it like a fact
} VariantProof;
enum { V2_GUESS_SIZES = 1u,     // every buffer is as long as the reads at fixed offsets need
       V2_GUESS_KINDS = 2u };   // a texture has the kind of number its values are used as, where all uses agree

// R86-69: Classify RDNA2 T# IMG_FORMAT ((word1 >> 20) & 0x1ffu) into exact normalized range class:
//   1 = UNORM ([0.0f, 1.0f], finite & non-negative), 2 = SNORM ([-1.0f, 1.0f], finite), 0 = other/float/int.
static inline uint32_t v2ViewNormKind(uint32_t word1) {
  switch ((word1 >> 20) & 0x1ffu) {
    case 1u: case 7u: case 14u: case 23u: case 50u: case 56u: case 65u:
    case 130u: case 133u: case 134u: case 136u:
    case 169u: case 170u: case 171u: case 172u: case 173u: case 174u:
    case 175u: case 177u: case 181u: case 182u:
      return 1u;
    case 2u: case 8u: case 15u: case 24u: case 57u: case 66u: case 176u: case 178u:
      return 2u;
    default:
      return 0u;
  }
}

static inline uint32_t vproofLookupMinBuf(const VariantProof *vp, uint16_t bp_slot, uint16_t uw, uint32_t fbyte) {
  if (!vp) return 0u;
  uint32_t n = vp->n_min_bufs < VARIANT_MAX_MINBUF ? vp->n_min_bufs : VARIANT_MAX_MINBUF;
  for (uint32_t i = 0; i < n; i++) {
    const VariantMinBuf *m = &vp->min_bufs[i];
    if (m->bp_slot == bp_slot &&
        (bp_slot != 0xfffeu || (m->user_word == uw && m->first_byte == fbyte))) {
      return m->min_bytes;
    }
  }
  return 0u;
}

static inline void vproofMergeMinBuf(VariantProof *vp, uint16_t bp_slot, uint16_t uw, uint32_t fbyte, uint32_t bytes) {
  if (!vp) return;
  uint16_t key_uw = (bp_slot == 0xfffeu) ? uw : 0xffffu;
  uint32_t key_fb = (bp_slot == 0xfffeu) ? fbyte : 0u;
  uint32_t n = vp->n_min_bufs < VARIANT_MAX_MINBUF ? vp->n_min_bufs : VARIANT_MAX_MINBUF;
  for (uint32_t i = 0; i < n; i++) {
    VariantMinBuf *m = &vp->min_bufs[i];
    if (m->bp_slot == bp_slot && m->user_word == key_uw && m->first_byte == key_fb) {
      if (bytes < m->min_bytes) m->min_bytes = bytes;
      return;
    }
  }
  if (vp->n_min_bufs < VARIANT_MAX_MINBUF) {
    vp->min_bufs[vp->n_min_bufs++] = (VariantMinBuf){
      .bp_slot = bp_slot, .user_word = key_uw, .first_byte = key_fb, .min_bytes = bytes
    };
  }
}

// Facts for shaders that run our own Metal text (src/gfx/text_facts.tsv, runs/research/text-facts.md). Kept as min_bufs, because more is always as good:
//  - V2_ROW_KEY(slot): BUF slot s is an array of rows (bounds mode 0 or 1, linear, one address window); min_bytes = bytes in a row.
//  - bp_slot 0xfffe, user_word, first_byte: the descriptor the shader itself loads from there names a typed buffer whose elements are plain dwords
//    (32 bits a channel, channels in order), linear and in one address window; min_bytes = dwords in an element. An all-zero descriptor counts as 4: nothing is in range.
//    first_byte + 1 is the same for elements of four 16 bit floats (format 71); min_bytes = channels, 4.
#define V2_ROW_KEY(slot) ((uint16_t)(0x4000u | (slot)))
// host window test as in nbDecodeSlot (BIND_OP_BUFFER)
static inline int v2BufInOneWindow(const uint32_t w[4]) {
  const uint64_t bva = (uint64_t)w[0] | ((uint64_t)(w[1] & 0xffffu) << 32), m = bva & 0xffffffffffull;
  const uint32_t stride = (w[1] >> 16) & 0x3fffu, band = (uint32_t)(m >> 30);
  const uint64_t sz = stride ? (uint64_t)stride * w[2] : (uint64_t)w[2];
  return ((bva >> 40) & 0xffull) != 0xc5ull && band - 512u < 508u && sz && ((m + sz + 63u) >> 30) == (m >> 30);
}
static inline uint32_t v2PlainDwords(const uint32_t w[4], int halves) {
  if (!(w[0] | w[1] | w[2] | w[3])) return 4u;
  const uint32_t f = (w[3] >> 12) & 0x7fu, sel = w[3] & 0xfffu;
  const uint32_t n = f >= 20u && f <= 22u ? 1u : f >= 62u && f <= 64u ? 2u : f >= 72u && f <= 74u ? 3u : f >= 75u && f <= 77u ? 4u : 0u;
  const uint32_t have = halves ? (f == 71u ? 4u : 0u) : n, bytes = halves ? 8u : 4u * n;
  uint32_t same = 0u;   // leading channels that are not moved
  while (same < 4u && ((sel >> (3u * same)) & 7u) == 4u + same) same++;
  if ((w[1] >> 31) || (w[3] & 0x00800000u) || (w[3] >> 28 & 3u) > 1u || (w[0] & 3u) || ((w[1] >> 16) & 3u) || !((w[1] >> 16) & 0x3fffu) || !v2BufInOneWindow(w)) return 0u;
  return ((w[1] >> 16) & 0x3fffu) < bytes ? 0u : have < same ? have : same;
}

static inline int vproofLookupTb(const VariantProof *vp, uint16_t bp_slot, uint16_t uw, uint32_t fbyte) {
  if (!vp) return -1;
  uint32_t n = vp->n_tb_specs < VARIANT_MAX_TB ? vp->n_tb_specs : VARIANT_MAX_TB;
  for (uint32_t i = 0; i < n; i++) {
    const VariantTbSpec *t = &vp->tb_specs[i];
    if (t->bp_slot == bp_slot &&
        (bp_slot < V2_RAW_VIEW || (t->user_word == uw && t->first_byte == fbyte))) {
      return (t->mode >= 1u && t->mode <= 31u) || (t->mode >= 33u && t->mode <= 36u) ? (int)(t->mode - 1u) : -1;   // 33 to 36: 16-bit parts (DX_TB_D16)
    }
  }
  return -1;
}

static inline void vproofMergeTb(VariantProof *vp, uint16_t bp_slot, uint16_t uw, uint32_t fbyte, uint8_t mode) {
  if (!vp || mode == 0u) return;
  uint16_t key_uw = (bp_slot == 0xfffeu || bp_slot == V2_RAW_VIEW) ? uw : 0xffffu;
  uint32_t key_fb = (bp_slot == 0xfffeu || bp_slot == V2_RAW_VIEW) ? fbyte : 0u;
  uint32_t n = vp->n_tb_specs < VARIANT_MAX_TB ? vp->n_tb_specs : VARIANT_MAX_TB;
  for (uint32_t i = 0; i < n; i++) {
    VariantTbSpec *t = &vp->tb_specs[i];
    if (t->bp_slot == bp_slot && t->user_word == key_uw && t->first_byte == key_fb) {
      if (mode == 0xfeu) return; // empty/null observation does not override known mode
      if (t->mode == 0xfeu) t->mode = mode;
      else if (t->mode != mode) t->mode = 0xffu; // polymorphic conflict
      return;
    }
  }
  if (vp->n_tb_specs < VARIANT_MAX_TB) {
    vp->tb_specs[vp->n_tb_specs++] = (VariantTbSpec){
      .bp_slot = bp_slot, .user_word = key_uw, .first_byte = key_fb, .mode = mode
    };
  }
}

static inline int vproofBit(const uint64_t mask[4], uint32_t s) {
  return (s < VARIANT_MAX_SLOTS) ? (int)((mask[s >> 6] >> (s & 63u)) & 1ull) : 0;
}
static inline void vproofSetBit(uint64_t mask[4], uint32_t s) {
  if (s < VARIANT_MAX_SLOTS) mask[s >> 6] |= (1ull << (s & 63u));
}

// Compact 12-byte serialized slot descriptor (ABI-identical to ExecBindSlot in include/exec.h).
typedef struct {
  uint16_t user_word;
  uint8_t  space;
  uint8_t  opcode_class;
  uint32_t first_byte;
  uint32_t flags;
} BindSlotDesc;
_Static_assert(sizeof(BindSlotDesc) == 12u, "BindSlotDesc must be 12 bytes");

// Forward declaration to keep access2.h includable outside gpuc2 internals (e.g. gfx/exec).
typedef struct V2Func V2Func;

void     gpuc2BindPlanInit(BindPlan *p);
void     gpuc2BindPlanFree(BindPlan *p);
int      gpuc2BindPlanCopy(BindPlan *dst, const BindPlan *src);
int      gpuc2PlanBindings(const V2Func *fn, BindPlan *out);
uint32_t gpuc2BindPlanExtractSlots(const BindPlan *p, BindSlotDesc *out, uint32_t max_slots);
void     gpuc2VariantProofDigest(const BindPlan *p, const VariantProof *vp, uint8_t out_sha256[32]);
void     gpuc2BindPlanDump(const BindPlan *p, FILE *fp, const char *label);

#ifdef __cplusplus
}
#endif
#endif
