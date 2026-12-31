// gpu_abi.h: Single frozen POD source of truth shared across mem, tex, shader (Rust), and exec.
// Versioned by Coordinator only; verified on every build by C _Static_assert and Rust layout tests.
#ifndef XNATIVE_GPU_ABI_H
#define XNATIVE_GPU_ABI_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { XN_GPU_ABI_VERSION = 1 };

// Self-validating descriptor tags (buffers stay native 16-byte hardware descriptors).
enum {
  XN_DESC_IMAGE_W0 = 0x54230001u,
  XN_DESC_IMAGE_W7 = 0xABDCFFFEu,
  XN_DESC_SAMPLER_W3 = 0x53230001u,
  XN_DESC_SAMPLER_TAG = 0x5Eu,
  XN_RAW_SAMPLER_ROWS = 272u,
  XN_RAW_SAMPLER_MIN_CAP = 512u
};

// Buffer 0 of every compiled shader stage (little-endian Metal constant buffer layout).
typedef struct {
  uint64_t user;            // GPU address of stage user_words dwords
  uint64_t window;          // GPU address of 1024 uint64 deltas: host = t + window[t >> 30]
  uint64_t views;           // GPU address of GpuViewRow[nviews]; row 0 is reserved null
  uint64_t samplers;        // GPU address of GpuSamplerRow[nsamplers]; row 0 is reserved null
  uint32_t nviews;
  uint32_t nsamplers;
  uint64_t fault;           // GPU address of GpuFault (first bad descriptor recorded atomically)
  uint32_t addr_hi[2];      // High 32 bits of 32-bit table bases: [0] views/resources, [1] samplers
  uint64_t reserved;        // GPU address of GpuRtTable (0 when HW RT disabled/inactive)
  uint32_t dispatch[3];     // Compute/mesh group count
  uint32_t tag;             // Op/draw tag written into GpuFault on bad descriptor
  uint32_t group_base[3];   // Compute/mesh base group offset
  uint32_t pad1;
} GpuEnv;

typedef struct {
  uint32_t count;           // Atomic counter of faults
  uint32_t tag;             // GpuEnv.tag of first fault
  uint64_t address;         // Guest VA where descriptor words were read (0 if unknown)
  uint32_t words[8];        // Offending descriptor words
} GpuFaultOne;

typedef struct {
  GpuFaultOne image;
  GpuFaultOne sampler;
} GpuFault;

typedef struct {
  uint64_t read;            // MTLResourceID for read/sample view (0 if none)
  uint64_t write;           // MTLResourceID for UAV/storage view (0 if none)
  uint32_t word1;           // Metadata word 1 (dimensions/format info)
  uint32_t word3;           // Metadata word 3 (mip/slice/clamp info)
  uint32_t levels;          // Mip level count
  uint32_t generation;      // Generation counter checked against descriptor w5
} GpuViewRow;

typedef struct {
  uint64_t sampler;         // MTLResourceID for regular sampler
  uint64_t compare;         // MTLResourceID for comparison sampler
  uint32_t generation;      // Generation counter
  uint32_t pad[3];
} GpuSamplerRow;

// Unified texture conversion job shared word-for-word by tex (producer) and exec (runner).
// Eliminates TexJob vs ExecConvert struct drift.
typedef struct {
  uint32_t kernel;          // Kernel index (0..4 => 1<<k byte element size)
  uint32_t texture;         // ExecHandle of Metal twin texture
  uint16_t level;
  uint16_t slice;
  uint16_t to_title;        // 0: guest->twin, 1: twin->guest
  // MC2-LIVEEXEC step 3 (D-LEAD-I1-BLIT): where a guest->twin job reads [va, va + bytes). GPU_CONV_SRC_GUEST (0, every
  // old path): guest memory at GPU time (memGpuAddr). GPU_CONV_SRC_LANE_IMAGE (1): the copy of those guest bytes the
  // item's lane blit made (ExecCohLane.blits, encoded first in the op's ticket); the exec reads the image's raw device
  // address. Split from the old 32-bit to_title (values 0/1): the layout, the size and old captures are unchanged.
  // MC2-LIVEEXEC export step (plan (a)), a twin->guest job: what each atomic unit (1 << kernel bytes) is diffed against
  // before a store (only changed units are stored, one aligned store each). GUEST (0): none, the old write-back.
  // LANE_IMAGE (1): the lane image of the item's op (execConvertActionImg), which must hold the whole job.
  // LANE_PARTIAL (2): that image where it holds the unit, guest bytes now elsewhere (a partial import); WP4 step 4:
  // elsewhere the item's befores where they hold it. BEFORE (3, WP4 step 4): the item's befores
  // (execConvertActionBefore: the core's L2 GuestNowOrSnapshot, captured at issue under the page tracker's unit
  // locks: the fault snapshot where the CPU stored since the take, guest bytes at issue elsewhere), which must hold the
  // whole job.
  uint16_t src_kind;
  uint64_t va;              // Guest VA of tiled/linear bytes
  uint64_t bytes;           // Byte span at va
  uint32_t param[8];        // Kernel-specific tiling & rect parameters
} GpuConvertJob;
enum { GPU_CONV_SRC_GUEST = 0, GPU_CONV_SRC_LANE_IMAGE = 1, GPU_CONV_SRC_LANE_PARTIAL = 2, GPU_CONV_SRC_BEFORE = 3 };
_Static_assert(sizeof(GpuConvertJob) == 64, "GpuConvertJob ABI (captures, the convert kernel's Job)");

// Metal 4 Hardware Raytracing GPU-resident registry tables (pointed to by GpuEnv.reserved).
enum {
  XN_RT_MAX_TLAS = 64u,
  XN_RT_BLAS_HASH_SIZE = 16384u,
  XN_RT_TLAS_VALID = 1u,
  XN_RT_TLAS_HAS_META = 2u,
  XN_RT_TLAS_MISSING_BLAS = 4u
};

// Open-addressed GPU hash table entry mapping guest BLAS VA -> Metal 4 primitive AS + RDNA2 tri_node_ptr map.
typedef struct {
  uint64_t guest_va;        // 256B-aligned guest BLAS GPU VA (0 = empty, 1 = tombstone)
  uint64_t mtl_res_id;      // MTLResourceID of primitive acceleration structure
  uint64_t prim_ptrs_gpu;   // GPU addr of uint32_t[] mapping flat prim_idx -> RDNA2 tri_node_ptr (0 if unindexed)
  uint64_t geom_bases_gpu;  // GPU addr of uint32_t[] mapping geom_idx -> flat prim base (0 if single-geom)
  uint32_t geom_count;      // Number of geometries in BLAS
  uint32_t total_tris;      // Total triangles across all geometries
  uint32_t flags;           // Bit 0: valid, Bit 1: indexed
  uint32_t indexed_tris;    // Atomic count of distinct triangles indexed by rt_index_blas
} GpuRtBlasEntry;

// Per-instance metadata written by rt_convert_instances & rt_index_tlas (48 bytes).
typedef struct {
  uint32_t inst_node_ptr;   // Exact guest RDNA2 TLAS instance node ptr ((off>>3)|6), or synthesized
  uint32_t word0;           // Guest TLAS inst_node +0x30: (mask<<24) | (instID & 0xffffff)
  uint32_t word1;           // Guest TLAS inst_node +0x34: (flags<<24) | (contrib & 0xffffff)
  uint32_t blas_base_shr8;  // Guest BLAS VA >> 8
  uint64_t blas_prim_ptrs;  // GPU addr of BLAS uint32_t[] prim_ptrs (0 if unindexed)
  uint64_t blas_geom_bases; // GPU addr of BLAS uint32_t[] geom_bases (0 if single-geom)
  uint32_t blas_geom_count;
  uint32_t blas_total_tris;
  uint64_t pad;
} GpuRtInstMeta;

// Active Metal 4 TLAS slot (48 bytes).
typedef struct {
  uint64_t guest_va;        // 256B-aligned guest TLAS GPU VA (0 = empty)
  uint64_t mtl_res_id;      // MTLResourceID of Metal 4 instance_acceleration_structure
  uint64_t inst_meta_gpu;   // GPU addr of GpuRtInstMeta[inst_count]
  uint32_t inst_count;      // Number of instances in TLAS
  uint32_t flags;           // XN_RT_TLAS_*
  uint64_t generation;      // Monotonic build counter
  uint64_t rows_gpu;        // GPU addr of float[inst_count][12], object to world by rows (--hw-rt only), or 0
} GpuRtTlasEntry;

// Top-level GPU RT table pointed to by GpuEnv.reserved (32 + 64*48 = 3104 bytes).
typedef struct {
  uint32_t count;           // Active TLAS high-water mark (<= XN_RT_MAX_TLAS)
  uint32_t enabled;         // Nonzero iff HW RT is active
  uint64_t blas_hash_gpu;   // GPU addr of GpuRtBlasEntry[XN_RT_BLAS_HASH_SIZE]
  uint64_t pad[2];
  GpuRtTlasEntry tlas[XN_RT_MAX_TLAS];
} GpuRtTable;

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(GpuRtBlasEntry) == 48, "GpuRtBlasEntry must be 48 bytes");
_Static_assert(sizeof(GpuRtInstMeta) == 48, "GpuRtInstMeta must be 48 bytes");
_Static_assert(sizeof(GpuRtTlasEntry) == 48, "GpuRtTlasEntry must be 48 bytes");
_Static_assert(sizeof(GpuRtTable) == 32 + 64 * 48, "GpuRtTable size");
_Static_assert(sizeof(GpuEnv) == 96, "GpuEnv must be 96 bytes");
_Static_assert(offsetof(GpuEnv, user) == 0, "GpuEnv.user offset");
_Static_assert(offsetof(GpuEnv, window) == 8, "GpuEnv.window offset");
_Static_assert(offsetof(GpuEnv, views) == 16, "GpuEnv.views offset");
_Static_assert(offsetof(GpuEnv, samplers) == 24, "GpuEnv.samplers offset");
_Static_assert(offsetof(GpuEnv, nviews) == 32, "GpuEnv.nviews offset");
_Static_assert(offsetof(GpuEnv, nsamplers) == 36, "GpuEnv.nsamplers offset");
_Static_assert(offsetof(GpuEnv, fault) == 40, "GpuEnv.fault offset");
_Static_assert(offsetof(GpuEnv, addr_hi) == 48, "GpuEnv.addr_hi offset");
_Static_assert(offsetof(GpuEnv, reserved) == 56, "GpuEnv.reserved offset");
_Static_assert(offsetof(GpuEnv, dispatch) == 64, "GpuEnv.dispatch offset");
_Static_assert(offsetof(GpuEnv, tag) == 76, "GpuEnv.tag offset");
_Static_assert(offsetof(GpuEnv, group_base) == 80, "GpuEnv.group_base offset");
_Static_assert(sizeof(GpuFaultOne) == 48, "GpuFaultOne must be 48 bytes");
_Static_assert(sizeof(GpuFault) == 96, "GpuFault must be 96 bytes");
_Static_assert(sizeof(GpuViewRow) == 32, "GpuViewRow must be 32 bytes");
_Static_assert(sizeof(GpuSamplerRow) == 32, "GpuSamplerRow must be 32 bytes");
_Static_assert(sizeof(GpuConvertJob) == 64, "GpuConvertJob must be 64 bytes");
#endif

#ifdef __cplusplus
}
#endif
#endif
