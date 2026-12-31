// Metal 4 executor for the game's queues. Holds the title's queues on the host, can spread them over several Metal 4 command queues
// (XNATIVE_ASYNC_COMPUTE=1; 0 is one serial queue) and retires work by tickets that count over all queues.
#ifndef XNATIVE_EXEC_H
#define XNATIVE_EXEC_H

#include <stddef.h>
#include <stdint.h>
#include "gpu_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

enum { EXEC_VERSION = 1 };

// Word 7 of an image descriptor for row 0 when the game named a texture and we could not make its view. XN_DESC_IMAGE_W7
// there means that the game asked for an empty view. Shaders check words 0, 4, 5 and 6 only: both read as empty.
enum { XN_DESC_IMAGE_W7_FAILED = 0xABDCFFFCu };

typedef struct Exec Exec;
typedef struct Mem Mem;
typedef struct ExecFence ExecFence;
typedef uint32_t ExecHandle;
typedef enum { EXEC_OK, EXEC_E_DEVICE, EXEC_E_DESC, EXEC_E_FULL } ExecErr;

// EXEC_MAPS_VA_FREE (set only by execMapAsyncVaFree): a stream of unmaps alone (every page_list entry MEM_NONE),
// queued only once every GfxSubmit in flight when the VA was freed has retired and execVaInUse was 0. Its run waits for the exact accessors
// (map_live_req), not for every hardware queue. For the MAPS queue only.
// EXEC_MAPS_EPOCH (set only by execMapAsyncEpoch for held guest unmaps): the same shape rule, queued only once no item with arrival <= A
// (execArrivals at the guest's unmap call) is queued, fence-held or running, and execEnded >= E (the tickets committed when that first held;
// execMapsEpochReady / execMapsEpochEnded). It waits for as little.
enum { EXEC_ORDER_TOTAL = 1, EXEC_TIMES = 2, EXEC_MAPS_VA_FREE = 4, EXEC_MAPS_EPOCH = 8 };

typedef enum {
  EXEC_OP_PASS, EXEC_OP_DISPATCH, EXEC_OP_COPY, EXEC_OP_CLEAR,
  EXEC_OP_BARRIER, EXEC_OP_LABEL, EXEC_OP_RESOLVE, EXEC_OP_MAP, EXEC_OP_LIST,
  EXEC_OP_BUILD_AS, EXEC_OP_COPY_AS,
  EXEC_OP_QUERY_ZERO   // at: the first occlusion slot | how many less one << 16; their counts start from zero
} ExecOpKind;
typedef struct { uint32_t op, at; } ExecOp;

enum {
  EXEC_STAGE_GEOMETRY = 1, EXEC_STAGE_PIXEL = 2,
  EXEC_STAGE_COMPUTE = 4, EXEC_STAGE_COPY = 8, EXEC_STAGE_ALL = 15,
  EXEC_BARRIER_BUFFER_ONLY = 0x100u,
  EXEC_BARRIER_WAR_ONLY = 0x200u,
  EXEC_BARRIER_NEEDS_ALIAS = 0x400u,
  // The title asked for an aliasing edge (legacy D3D12 ALIASING barrier, or an enhanced texture barrier from LAYOUT_UNDEFINED). Survives merging
  // (OR). By default it changes nothing, NEEDS_ALIAS already forces the visibility; XNATIVE_BAR_VIS_MODE 2 / 3 keep ResourceAlias while such a
  // request is pending.
  EXEC_BARRIER_EXPLICIT_ALIAS = 0x800u,
  // Classes of the title's barrier, merged over coalesced records. Stage logic ignores them (execStagesToMtl / xnBarScopeReason test only stage bits
  // and NEEDS_ALIAS).
  // TEX_ONLY (AND-merged): every record names an in-range non-buffer resource (the dual of BUFFER_ONLY).
  // AFTER_WRITES (OR-merged): some record's consumer side may write (UAV / COPY_DEST / RT / DS write / COMMON / any access outside the read set, UAV
  // or ALIASING barrier); an unclassified record counts as writing.
  // RAR (AND-merged): every record is read -> read (non-COMMON, reads only, no UNDEFINED layout, no DISCARD).
  // COPY_ONLY (AND-merged): every record's producer side is copy only (D3D12 SYNC_COPY / COPY_* states).
  EXEC_BARRIER_TEX_ONLY = 0x1000u,
  EXEC_BARRIER_AFTER_WRITES = 0x2000u,
  EXEC_BARRIER_RAR = 0x4000u,
  EXEC_BARRIER_COPY_ONLY = 0x8000u,
  // Set only when a real SharedLinear texture (execTextureIsShared) is in the barrier. A NULL UAV barrier sets EXEC_BARRIER_NEEDS_ALIAS alone, or
  // every such barrier would mark the encoder dirty.
  EXEC_BARRIER_SL_TEX = 0x10000u,
  // exec_bar_chain.h. SAME_CALL: from the same barrier call of the game as the barrier op in front of it, so it does not follow that one.
  // CHAIN_ONLY: a read -> read record whose new readers are other stages. It asks for no wait for the old readers, but the new ones wait for
  // what the old ones had to wait for. Never merged with another barrier.
  EXEC_BARRIER_SAME_CALL = 0x20000u,
  EXEC_BARRIER_CHAIN_ONLY = 0x40000u,
  // LOOK_ONLY (with CHAIN_ONLY): in the stream's array of barriers but named by no op, so nothing runs differently: the executor only counts
  // whether its waits would have been missing. range_off, range_n: how many dispatches and copies the stream had in front of it.
  EXEC_BARRIER_LOOK_ONLY = 0x80000u,
  EXEC_BARRIER_FLAGS = EXEC_BARRIER_BUFFER_ONLY | EXEC_BARRIER_WAR_ONLY | EXEC_BARRIER_NEEDS_ALIAS | EXEC_BARRIER_EXPLICIT_ALIAS |
                       EXEC_BARRIER_TEX_ONLY | EXEC_BARRIER_AFTER_WRITES | EXEC_BARRIER_RAR | EXEC_BARRIER_COPY_ONLY |
                       EXEC_BARRIER_SL_TEX | EXEC_BARRIER_SAME_CALL | EXEC_BARRIER_CHAIN_ONLY | EXEC_BARRIER_LOOK_ONLY
};
// Optional live hint, in guest 64 KiB pages [first_page, end_page). Empty means unknown. Never cache a VA mapping decision across submissions. Exact
// sub-ranges per resource are in ExecStream.bar_ranges[range_off .. range_off + range_n), at most EXEC_BAR_MAX_RANGES; range_n == 0 falls back to
// [first_page, end_page) or a global check.
enum { EXEC_BAR_MAX_RANGES = 16u };
typedef struct { uint32_t first_page, end_page; } ExecBarRange;
typedef struct { uint32_t after, before, first_page, end_page, range_off, range_n; } ExecBarrier;

typedef struct { uint32_t user_at, user_words; } ExecStageData;
typedef struct {
  ExecStageData geometry, pixel, compute;
  uint64_t view_heap, sampler_heap;
  uint32_t nviews, nsamplers;
} ExecBind;

// Triangles that also cover the pixels they only touch (SHADER_OPT_CONSERVATIVE pipelines): drawn without an index
// buffer, three vertices a triangle, as rectangle lists are drawn with six.
#define EXEC_TOPO_WIDE_LIST 18u
#define EXEC_TOPO_WIDE_STRIP 20u
// A mesh draw has EXEC_TOPO_WIDE_LIST too: then every group is launched this many times and each copy draws its share of the triangles (mesh.c meshWide).
#define EXEC_WIDE_MESH_SLICES 3u
#define EXEC_WIDE_MESH_PRIMS 43u    // triangles of one copy: a mesh program with another limit was not widened (ShaderReflect.mesh_primitives)
static inline int execTopoWide(uint32_t t) { return t == EXEC_TOPO_WIDE_LIST || t == EXEC_TOPO_WIDE_STRIP; }
static inline int execTopoExpands(uint32_t t) { return t == 17u || t == EXEC_TOPO_WIDE_LIST || t == EXEC_TOPO_WIDE_STRIP; }
static inline uint32_t execTopoVertices(uint32_t t, uint32_t n) {
  return t == 17u ? n / 3u * 6u : t == EXEC_TOPO_WIDE_LIST ? n / 3u * 3u : t == EXEC_TOPO_WIDE_STRIP ? (n < 3u ? 0u : (n - 2u) * 3u) : n;
}
typedef struct {
  float viewport[6];
  int32_t scissor[4];
  float depth_bias, depth_bias_slope, depth_bias_clamp, blend[4], depth_bounds[2];
  uint32_t stencil_ref_front, stencil_ref_back;
  uint8_t cull, front_ccw, depth_clip, topology;   // topology: D3D12's 1..5, 17 a rectangle list, EXEC_TOPO_WIDE_*
  uint16_t shading_rate[2];
} ExecRaster;

enum {
  EXEC_DRAW_INDEXED = 1, EXEC_DRAW_MESH = 2, EXEC_DRAW_INDIRECT = 4,
  EXEC_DRAW_INDEX32 = 8, EXEC_DRAW_THREADS = 16,
  EXEC_DRAW_LIVE = 32, // non-queried raster draw may defer a missing legacy companion
  // Four disabled sample-zero bits in screen quad order. Zero for
  // old recordings and ordinary draws. No stream layout change.
  EXEC_DRAW_DISABLED_SHIFT = 8, EXEC_DRAW_DISABLED = 15u << EXEC_DRAW_DISABLED_SHIFT,
  // Test only (MASK_FIRST 2, xn_pass_twice.inc): a list that holds one draw in two forms. A: drawn as always; B: only when a pass is drawn again; Z: B's depth step.
  EXEC_DRAW_ARM_A = 1 << 12, EXEC_DRAW_ARM_B = 1 << 13, EXEC_DRAW_ARM_Z = 1 << 14
};

typedef struct {
  ExecHandle pipeline; uint32_t flags, raster, bind;
  uint32_t count[3], instances, first, base_vertex, base_instance;
  uint64_t index_va; uint32_t index_bytes;
  uint32_t query;
  uint64_t args_va; uint32_t args_stride, args_max;
  uint64_t count_va;
} ExecDraw;

enum { EXEC_LOAD, EXEC_CLEAR, EXEC_DISCARD };
typedef struct {
  ExecHandle texture; uint16_t level, slice;
  uint8_t load, discard_after, read_only, pad;
  float clear[4];
} ExecTarget;

typedef struct {
  ExecTarget color[8], depth, stencil;
  uint32_t width, height, layers, first_draw, draws;
} ExecPass;

typedef struct {
  ExecHandle pipeline; uint32_t flags, bind, count[3];
  uint32_t launch[2];
  uint64_t args_va; uint32_t args_stride, args_max;
} ExecDispatch;

typedef enum {
  EXEC_COPY_MEMORY, EXEC_COPY_TO_TEXTURE, EXEC_COPY_FROM_TEXTURE, EXEC_COPY_TEXTURE, EXEC_COPY_FILL, EXEC_COPY_BLIT,
  EXEC_COPY_SCALE
} ExecCopyKind;

typedef struct {
  uint32_t kind; ExecHandle from_texture, to_texture;
  uint16_t from_level, from_slice, to_level, to_slice;
  uint32_t plane, fill;
  uint64_t from_va, to_va, bytes, row_bytes;
  uint32_t from_origin[3], to_origin[3], size[3];
} ExecCopy;

typedef struct {
  ExecHandle texture; uint16_t level, slice;
  uint32_t plane, first_rect, rects; uint32_t words[4];
  uint64_t to_va, bytes;
} ExecClear;

typedef struct { int32_t left, top, right, bottom; } ExecRect;
typedef struct { uint64_t va, value; uint32_t bytes, clock; } ExecLabel;
typedef struct { uint32_t first, count; uint64_t to_va; uint32_t binary, inside; } ExecResolve;   // inside: the first result also includes the counts of this many slots after it
typedef GpuConvertJob ExecConvert;
typedef struct { uint64_t va; uint32_t first_page, pages; } ExecMap;

// Metal 4 Hardware Raytracing acceleration structure build/copy descriptors.
enum {
  EXEC_RT_BUILDER_NONE = 0u,
  EXEC_RT_BUILDER_BUILD = 1u,
  EXEC_RT_BUILDER_REHYDRATE = 2u,
  EXEC_RT_TYPE_TLAS = 0u,
  EXEC_RT_TYPE_BLAS = 1u,
  EXEC_RT_BUILD_ALLOW_UPDATE      = 1u << 0,
  EXEC_RT_BUILD_ALLOW_COMPACTION  = 1u << 1,
  EXEC_RT_BUILD_PREFER_FAST_TRACE = 1u << 2,
  EXEC_RT_BUILD_PREFER_FAST_BUILD = 1u << 3,
  EXEC_RT_BUILD_MINIMIZE_MEMORY   = 1u << 4,
  EXEC_RT_BUILD_PERFORM_UPDATE    = 1u << 5,
  EXEC_RT_GEOM_OPAQUE             = 1u << 0,
  EXEC_RT_GEOM_NO_DUP_ANYHIT      = 1u << 1,
  EXEC_RT_COPY_CLONE              = 0u,
  EXEC_RT_COPY_COMPACT            = 1u,
  EXEC_RT_COPY_DESERIALIZE        = 4u,
  EXEC_RT_WRITE_COMPACT_SIZE      = 5u // internal postbuild op, dst is an 8-byte buffer VA
};
typedef struct {
  uint64_t vertex_va;
  uint64_t vertex_stride;
  uint32_t vertex_count;
  uint32_t vertex_format;   // DXGI_FORMAT
  uint64_t index_va;
  uint32_t index_count;
  uint32_t index_format;    // DXGI_FORMAT (42=R32_UINT, 57=R16_UINT, 0=none)
  uint64_t transform_va;    // 3x4 row-major float matrix VA (0=identity)
  uint32_t geom_flags;      // EXEC_RT_GEOM_*
  uint32_t prim_base;       // Flat triangle prefix sum across geometries
} ExecRtGeom;
typedef struct {
  uint64_t dst_va;          // Guest DestAccelerationStructureData VA
  uint64_t src_va;          // Guest SourceAccelerationStructureData VA (refit/update)
  uint32_t type;            // EXEC_RT_TYPE_TLAS or EXEC_RT_TYPE_BLAS
  uint32_t flags;           // EXEC_RT_BUILD_*
  uint64_t instances_va;    // TLAS: guest VA of D3D12_RAYTRACING_INSTANCE_DESC[] (or ptr array)
  uint32_t instance_count;  // TLAS: instance count
  union {
    uint32_t is_ptr_array;  // TLAS: D3D12_ELEMENTS_LAYOUT_ARRAY_OF_POINTERS
    uint32_t blas_builder;  // BLAS: explicit BVH builder import, zero for legacy streams
  };
  uint32_t first_geom;      // BLAS: first index in ExecStream.rt_geoms
  uint32_t geom_count;      // BLAS: number of geometries
} ExecBuildAS;
typedef struct {
  uint64_t dst_va;
  uint64_t src_va;
  uint32_t mode;            // EXEC_RT_COPY_*
  uint32_t pad;
} ExecCopyAS;

typedef struct ExecStream {
  uint32_t version, flags;
  uint32_t nops, npasses, ndraws, ndispatches, ncopies, nclears, nrects, nbarriers, nlabels, nresolves,
           nmaps, npage_list, nrasters, nbinds;
  const ExecOp *ops; const ExecPass *passes; const ExecDraw *draws; const ExecDispatch *dispatches;
  const ExecCopy *copies; const ExecClear *clears; const ExecRect *rects; const ExecBarrier *barriers;
  const ExecLabel *labels; const ExecResolve *resolves; const ExecMap *maps;
  const uint32_t *page_list; const ExecRaster *rasters; const ExecBind *binds;
  const uint8_t *upload; uint64_t upload_bytes;
  void (*done)(struct ExecStream *, void *ctx); void *ctx;
  uint32_t nbuild_as, ncopy_as, nrt_geoms, nbar_ranges;
  const ExecBuildAS *build_as; const ExecCopyAS *copy_as; const ExecRtGeom *rt_geoms;
  const ExecBarRange *bar_ranges;
} ExecStream;

typedef struct { uint32_t op; char what[92]; } ExecRefusal;
uint32_t execCheckWith(Exec *, const ExecStream *, ExecRefusal *list, uint32_t max);

typedef struct { uint32_t kind, first_op, ops, first_draw, draws; } ExecEncoder;

enum { EXEC_CHECK_FATAL = 1 };

typedef enum {
  EXEC_CMP_GE = 0,
  EXEC_CMP_EQ = 1,
  EXEC_CMP_NE = 2,
  EXEC_CMP_GT = 3
} ExecCmp;
enum { EXEC_ENDED_FAILED = 1, EXEC_ENDED_EXIT_SKIPPED = 2 };   // ExecConfig.ended's failed

typedef struct { uint64_t va; const uint32_t *pages; uint32_t n, _pad; } ExecEdit;   // a page edit, for ExecConfig.mapped_run
typedef struct {
  uint32_t flags;
  uint32_t queues;
  uint32_t view_rows, sampler_rows;
  // failed: 0 ok, EXEC_ENDED_FAILED the GPU failed it, EXEC_ENDED_EXIT_SKIPPED never submitted because the exit drain's gate refused it (has every
  // effect of a failure, but is not a GPU fault and not counted as a failed ticket).
  void (*ended)(void *ctx, uint64_t ticket, int failed); void *ctx;
  void (*fault)(void *ctx, const char *name, const char *detail);
  uint32_t (*mapped)(void *ctx, uint64_t va, const uint32_t *pages, uint32_t n, GpuConvertJob *jobs, uint32_t max);
  // May be NULL. All page edits of a run, when all of them have been made and before the first `mapped`, which still follows for every one
  // of them, in this order. Not called for a run that failed, nor while a recorder or a tap wants the jobs of each edit.
  void (*mapped_run)(void *ctx, const ExecEdit *edits, uint32_t n);
  // May be NULL. Before a run of page edits is staged: the jobs to run BEFORE the edits (they copy bytes that only the GPU has from the host texture
  // to the guest pages that lose their mapping). Same chunking as `mapped` (a return > max: call again for the rest). exec encodes them in a ticket
  // of their own that waits for every hardware queue and is committed before the edits' ticket, so they write the OLD pages.
  uint32_t (*premap)(void *ctx, uint64_t va, const uint32_t *pages, uint32_t n, GpuConvertJob *jobs, uint32_t max);
  // A fence over address ranges, against a deadlock between map_run -> texMapped -> wait_turn and current()/touch() -> slot.busy -> MAINT /
  // execProducerWait. map_acquire arms fence_id over maps[0..nmaps) and returns 1 if no overlapping slot has slot.busy != 0, else 0 (the fence stays
  // armed while they drain). map_release clears fence_id (or all fences when fence_id == 0) and wakes WaitTurn waiters.
  int (*map_acquire)(void *ctx, uint64_t fence_id, const ExecMap *maps, uint32_t nmaps);
  void (*map_release)(void *ctx, uint64_t fence_id);
  void (*presented)(void *ctx, uint64_t token, uint64_t host_ns);
  void *layer;
  uint64_t clock_hz;
  const char *archive;
  const char *shader_pack_dir; // optional native MSC replacements, read at device creation
  float scene_lod_bias; // optional minification correction for scaled anisotropic materials
  // May be NULL. A page edit is being queued: `mapped` follows when it is applied. Called in queue order with the queue lock
  // held: it must not call the executor or wait.
  void (*edit_queued)(void *ctx, uint64_t va, const uint32_t *pages, uint32_t n);
} ExecConfig;

Exec *execCreate(void *device, Mem *, const ExecConfig *, ExecErr *why);
void execDestroy(Exec *);

// Native binding slot, the compact 12-byte form of a slot in gpuc's BindPlan.
typedef struct {
  uint16_t user_word;    // Root user dword index (0..103)
  uint8_t  space;        // 0=resource heap, 1=sampler heap
  uint8_t  opcode_class; // 1=CB, 2=VIEW, 3=SAMPLER, 4=BUFFER
  uint32_t first_byte;   // Aligned byte offset from user[user_word]
  uint32_t flags;        // BIND_F_*
} ExecBindSlot;

// Constant samplers that a guest shader uses only for reads that name their level (src/gfx/gfx_exact_samp.h): no scene bias for them.
enum { EXEC_EXACT_SAMPS = 8, EXEC_EXACT_KNOWN = 1, EXEC_EXACT_UNSURE = 2 };   // UNSURE: what some ordinary read uses is not known, n = 0
typedef struct { uint32_t state, n, w[EXEC_EXACT_SAMPS][4]; } ExecExactSamps;
typedef struct {
  const void *geometry_lib, *pixel_lib, *compute_lib; size_t geometry_bytes, pixel_bytes, compute_bytes;
  uint8_t key[32];
  uint32_t simd, group[3], guest_group[3], mesh;
  uint32_t targets; uint32_t format[8], depth_format, samples;
  uint8_t blend[8][8], depth[8], stencil_front[4], stencil_back[4]; uint32_t write_mask[8];
  uint32_t strip_cut;
  uint32_t wave_split; // >1: multiply compute grid.z by wave_split (tg64 split of multi-wave zero-LDS group)
  // Optional native binding plan for bound compute/graphics variants (buffer 1 = NativeSlot*).
  const ExecBindSlot *bind_slots;
  uint32_t nbind_slots;
  ExecHandle fallback_pipeline; // optional legacy buffer(0) fallback pipeline handle
  uint64_t bind_plan_hash;
  const ExecBindSlot *geom_bind_slots;
  uint32_t ngeom_bind_slots;
  uint64_t geom_bind_plan_hash;
  const ExecBindSlot *pixel_bind_slots;
  uint32_t npixel_bind_slots;
  uint64_t pixel_bind_plan_hash;
  uint32_t nb_is_specialized;   // 1 = already a specialized variant (do not re-request specialization)
  const void *geom_msc_abi;     // optional mesh DxilAbi, independent of the fragment stage
  uint32_t geom_msc_abi_bytes;
  const void *msc_abi;          // optional compute or fragment DxilAbi
  uint32_t msc_abi_bytes;
  uint32_t cs_no_1d; // Nonzero only for a proven 1D-free compute program.
  uint32_t stage_stores; // XN_STAGE_STORES_* (0 = unknown: may write any buffer or image)
  uint32_t ps_stage_stores; // XN_STAGE_STORES_* of the pixel stage alone (graphics; 0 = unknown)
  uint32_t geom_stage_stores; // XN_STAGE_STORES_* of the geometry (VS / MS) stage alone (graphics; 0 = unknown)
  uint64_t guest_hash[3]; // optional gfxHash of the guest container (geometry, pixel, compute)
  const ExecExactSamps *exact_samps[3]; // of the same stages, kept by the caller for the whole run; NULL: not looked at
  // A stage's reflection has atomic64 (64-bit ulong texture atomics on RG32Uint/Sint). Without execSupportsAtomic64 the pipeline is refused at
  // creation; legacy draws check the bound RG32 atomic UAVs.
  uint8_t atomic64;
  // Only a pipeline with a 2x2 fade mask in its pixel shader: our translation of that shader without the mask, if it binds the same things. NULL: not known.
  const void *plain_pixel_lib; size_t plain_pixel_bytes;
  // GRID_LAYERS (src/exec/xn_grid_layers.inc): only a pipeline that sorts lamps or fog shapes into the grid of light tiles: its vertex program once more, made with
  // SHADER_OPT_GRID_LAYERS (a layer of the pass for each triangle). exec makes a second pipeline of it. NULL: no layered form.
  const void *layers_lib; size_t layers_bytes;
} ExecPipelineDesc;
// ExecPipelineDesc.stage_stores bits, the union over the program's stages. The per-stage bits below are only ever set when proven; they are carried
// in ps_stage_stores / geom_stage_stores and, for compute only, in stage_stores (never in a graphics union).
// IMG_STATIC: every image store / atomic of the stage writes through a static, slotted view (gpuc BindPlan img_wr_static) and the stage's bind-slot
// table is attached whole (or the plan has none); MSC stages also have every static WRITE slot as a DX_BIND_UAV of their ABI.
// RB_SLOT: the stage is this build's gpuc legacy MSL, whose image stores / atomics also mark the ticket's own slot row (env.tag slot field). Never
// set for an MSC (DXIL) stage, a shader-pack stage or a source override.
// NB_EXACT (compute only, BAR_DEFER route=nb): a gpuc legacy-MSL (native-bind, non-MSC) compute stage whose BindPlan is ALL_STATIC (no dynamic /
// escaped use), has no scratch / BVH access, and whose slot table is attached whole: every guest-memory access goes through one of its static CB /
// VIEW / SAMPLER / BUFFER slots (execNbResolveEx refuses any other slot class), so the slots are its exact access set.
enum { XN_STAGE_STORES_KNOWN = 1u, XN_STAGE_STORES_MEM = 2u, XN_STAGE_STORES_IMG = 4u,
       XN_STAGE_STORES_IMG_STATIC = 8u, XN_STAGE_STORES_RB_SLOT = 16u, XN_STAGE_STORES_NB_EXACT = 32u,
       XN_STAGE_STORES_NB_STATIC_WRITES = 64u };

// Hooks registered by GfxDevice: a fallback pipeline during play, and pipelines specialized in the background for shapes in heavy use.
typedef ExecHandle (*ExecNbFallbackFn)(void *ud, ExecHandle bound_pipe, int *deferred);
typedef void (*ExecNbSpecReqFn)(void *ud, ExecHandle bound_pipe, const void *proof_pair, uint32_t stage_mask);
void execSetNativeBindHooks(Exec *e, ExecNbFallbackFn fb_fn, ExecNbSpecReqFn spec_fn, void *ud);
void execInstallSpecializedPipe(Exec *e, ExecHandle base_pipe, ExecHandle spec_pipe, const void *proof_pair);   // proof_pair NULL: our own text made with facts
void execInstallFallbackPipe(Exec *e, ExecHandle base_pipe, ExecHandle fallback_pipe);

ExecHandle execPipeline(Exec *, const ExecPipelineDesc *, char why[160]);
int execHasPackedShader(Exec *, uint64_t guest_hash);
void execWireShader(Exec *, const void *lib, size_t bytes, uint64_t bind_plan_hash);   // the overhead wires for the pass behind the upscaler; not with a shader pack
// Mask (bit 0 = MS/VS or CS, bit 1 = PS) of base's shader-pack stages that an optional class spec must keep as base's own; the other stages may still
// be specialised. A mask of every stage = no spec.
int execPackHasMasked(Exec *, uint64_t guest_hash);   // the shader pack has this pixel shader with the 2x2 fade mask
unsigned execPackClassSpecKeepMask(Exec *, ExecHandle base, int is_compute);
typedef struct { uint32_t format, type, width, height, depth, levels, slices, samples, usage; } ExecTextureDesc;
ExecHandle execTexture(Exec *, const ExecTextureDesc *);
ExecHandle execTextureLazy(Exec *, const ExecTextureDesc *);
// Placed RT/DS texture backed by guest [va, va + guest_bytes). With XNATIVE_RT_ALIAS_SHARE=1 and when eligible, overlapping spans of guest pages
// share MTLHeapTypePlacement heaps; otherwise the same as execTexture().
ExecHandle execTexturePlaced(Exec *, const ExecTextureDesc *, uint64_t va, uint64_t guest_bytes, uint32_t d3d_flags);
enum {
  EXEC_DEMAT_ROWLESS        = 1u,
  EXEC_DEMAT_ALLOW_WRITTEN  = 2u,
  EXEC_DEMAT_REQUIRE_IDLE   = 4u,
  EXEC_DEMAT_ALLOW_UAV_ROWS = 8u,
  EXEC_DEMAT_IDLE_ROWS      = 16u,   // no work can read the rows any more: the CPU writes them, in any number of queues
};
int execTextureDematerializeEx(Exec *, ExecHandle, uint32_t flags);
int execTextureMaterialize(Exec *, ExecHandle);
int execTextureIsLazy(ExecHandle);
// Storage of read-only textures in shared heaps (src/exec/xn_places.h). Off until execPlacesStart; 0 = it could not start.
int  execPlacesStart(Exec *);
void execTexturePlace(ExecHandle lazy);   // right after execTextureLazy: gives it a place
void execPlacesLook(Exec *);              // gives places back whose GPU work has ended
typedef struct { uint64_t heaps, heap_bytes, free_bytes, places, place_bytes, waiting_bytes, made, made_late, late_max_ns, returned, returned_bytes, own,
  // Heaps released: prompts to the driver to give them to macOS, their time, by how much Metal's memory was smaller right after them,
  // and what was released since the last one, now and at most.
  prompts, prompt_ns, prompt_max_ns, prompt_freed, since_bytes, since_most,
  big, big_bytes, big_waiting_bytes, big_made, big_max_ns, big_returned, big_returned_bytes, rows_alone,
  leaving, stuck, emptied, fill[4], sizes[4], holes; } ExecPlacesStats;   // holes: pieces that free_bytes lie in, all heaps. sizes: heaps by the size most of their bytes are in, up to 16, 64, 256 KiB, larger. heaps chosen to be emptied, given up, emptied; heaps in use under 1/4, 1/2, 3/4 full, and fuller
    // big: xn_places.h. rows_alone: rows whose Metal view holds a place although the texture is gone
int  execPlacesStats(Exec *, ExecPlacesStats *out);   // 0 = off
// A large block-compressed texture (xnBcByLevel) as a normal one in a place, which has the levels
// from the first needed one on. 0: not such a texture, or no places. A conversion or a copy that needs a finer level makes it anew by
// itself; a level that is only named has to be told. A new level is zero where nothing is converted.
ExecHandle execTextureLazyByLevel(Exec *, const ExecTextureDesc *);
// `first` is needed (raise 0), from the next work queued on. Or (raise 1) nothing before `first` is needed any more: all work that
// used it has ended, and what is there will be converted again before it is used. Any thread. Levels: src/exec/xn_tex_levels.h.
// Who knows which levels of a by_level texture will soon get more parts (xnTmDue): asked with the texture's id before rows show a level
// with gaps. It may take no lock that somebody holds who calls the executor. fn NULL: nobody, no level is due.
void execLevelsDue(Exec *, uint32_t (*fn)(void *ctx, uint32_t id), void *ctx);
void execTextureId(ExecHandle, uint32_t id);
// Conversions that will reach the executor with a page edit (ExecConfig.mapped) count as queued from now on, until they are encoded.
void execConvertExpect(const ExecConvert *, uint32_t n);
void execTextureTellPlace(Exec *, ExecHandle);   // one line on stderr, once it has storage: did another texture lie there before?
void execTextureFirst(Exec *, ExecHandle, uint32_t first, int raise);
uint32_t execTextureHeld(ExecHandle);   // the first level that a by_level texture has now; UINT32_MAX = no storage
typedef struct { uint64_t finer, coarser, copied_bytes, zero_bytes, ns, max_ns, waiting,   // waiting: textures that can get smaller
  moved, moved_bytes, move_ns, move_max_ns, move_frame_max_ns,   // made anew elsewhere to empty a heap; the longest one, and of all in one frame
  off0[3],         // made anew in a ticket that is not queue 0's: finer, coarser, moved
  switches, switches_held, late_parts,   // rows given finer levels; those that waited for more queued conversions; a conversion of such a level up to 2 frames later
  staged_met,      // staged rows that showed a texture made anew
  rows_released, rows_released_most, rows_released_changed,   // released and not dropped yet: now, the most at once; changes made in such rows
  rows_of_others,  // waiting row changes not made, because the row belongs to another texture by then, and shows it
  rows_ended,      // not made either: the row has ended, or is staged with something else
  rows_looked, rows_wrong,   // XNATIVE_MEMGATE=1: rows compared with their textures; those that showed something else, at each look
  staged_through,  // rows staged over one that was staged itself, with what that one shows: no work had been handed over in between
  same_staged,     // XNATIVE_MEMGATE=1: the same with work in between, for another row of the same texture (xn_same_staged.h): waits that were not needed
  same_no[8],      // and not, by XN_SAME_*. Asked again with a row of the slot's own, a write counts twice
  staged_late,     // rows not staged, because the change of the row they were to show still waited
  staged_late_runs, staged_kept, staged_kept_runs,   // of those: the change was already running on the GPU; and rows staged over the view that such a change keeps (STAGE_KEPT), of these: over one that runs
  stage_busy,      // rows not staged, because a change of their own still ran (STAGE_BUSY_ROW); most slots then get a row of their own
  // Rows that went into a slot unstaged, over another live row and with older work unfinished, while a change of their own had not run ([ROW_LATE]):
  // all; those that showed the stand-in (black) then, over a row that did not; those that showed another texture, because they were staged themselves.
  row_late, row_late_black, row_late_other,
  staged_no_storage,   // staged rows released while their texture still had no storage: they show nothing until it comes
  late_black_staged, late_black_refused,   // rows that showed nothing yet, staged over the slot's old texture although their upload was over (LATE_BLACK); and those that could not be
  row_gaps_beside, staged_kept_old,   // of row_gaps: in a ticket of another queue than 0, where nothing puts it right before the ticket ends; and rows that kept the old texture instead (STAGED_WHOLE), once per ticket
  row_gaps, row_unfilled,   // staged rows of a by_level texture changed while no filled level passed level_ok, or its rows showed none ([ROW_GAPS]); and while none was filled at all
  // XNATIVE_MEMGATE=1: changes of staged rows that would have come too early and were held back; [0]: the texture got storage, [1]: it was made
  // anew for a new usage; [2]: its upload had overtaken older draws, once per row. Of the first two, more: another upload of the texture was
  // queued; beside: queue 0 or 1 had an unfinished ticket for which this one did not wait, an upper limit: that work could read the slot,
  // whether it did is not known.
  early[3], early_more, early_beside,
  // Tickets that changed only rows of [2], the CPU time of these changes, and the other queues with unfinished work they waited for. An upper
  // limit of what holding back costs: without it the same rows would have been changed earlier, some in tickets of their own too.
  early_tickets, early_ns, early_waits,
  // Rows changed for a draw while work handed over before they were staged was not even encoded (it waits for a fence or a label on another
  // queue): that work finds the new texture. past_tickets: tickets with such rows.
  past_older, past_tickets,
  wait_tickets, wait_ns, wait_max_ns,   // tickets of queue 0 that waited for other queues because of it; roughly how long the queue stood still
  late_filled[3],
  shown_never, shown_queued,   // levels that rows were given though no conversion had run, or while one put before the draw was queued: both must be 0
  shown_ahead,                 // levels that rows were given for a draw while only conversions put after it were queued
  staged_ahead,                // and the same for a row that was staged
  // execStageOwnWrites. ours_let: rows staged for a texture that only our own conversions can write; ours_no: not staged, because of a
  // writable view, as a render target, because the game may write the storage, because it could be written from the start.
  // ours_written: such a texture that the game could write later (must be 0); ours_copied: copies of the game into one.
  ours_let, ours_no[4], ours_written, ours_copied,
  staged_tickets, staged_rows, staged_most, staged_frame_most,   // tickets that gave staged rows their own texture, those rows, the most in one ticket and 3D frame
  // Conversions on hardware queue 2 into a level that rows show, while an earlier ticket with shaders runs and this one does not wait
  // for it: levels of by_level textures, those of them that rows show only since shown_ahead, and levels of all other textures with
  // rows. At most: nobody knows whether a shader reads that row.
  under_draw, under_draw_ahead, under_draw_whole,
  // Only with XNATIVE_MEMGATE=1. A filled level stayed hidden, because one between it and the shown ones was missing: how often, for how
  // many 3D frames in all and at most (those that ended), how many still do, and the sum of the frames + 1 in which those began.
  gaps, gap_frames, gap_max_frames, gap_open, gap_open_since,
  shown_part,      // levels given to rows with blocks that nothing has filled, and nothing queued for them ([TM_PART])
  no_clear,                           // read-only textures of a format that cannot be zeroed (depth 32 with stencil 8): storage of their own
  kept_young,                         // released while a ticket with them had not ended: kept for good, must be 0
  cleared, cleared_bytes, clear_ns,   // textures not made by level whose new storage was zeroed before its first use (clear_ns: g_xn_levels_check)
  shown_due,       // levels given to rows with gaps although a missing part was due: must be 0
  shown_no_page,   // the same with nothing due: the missing parts have no page
  shown_last,      // times rows were given a last resort, a level with gaps or before one that is still to come, instead of nothing at all
  present_rows, tail_rows,   // pictures finished on the presenter's queue while row changes were pending; passes not ended early only because of those
  rows_slept, changes_awake, changes_asleep,   // row changes that only wait (ROWS_SLEEP): put to sleep so far; that count as pending now; that sleep now
  due_held, due_alone, due_long,   // levels held back for a due part; those without another level to show; those for more than 60 3D frames
  late_page_there, late_page_later,   // late_filled, by whether the part was due when the level was shown
  held_long,       // levels given to rows although conversions were still queued: for more than 8 3D frames there had always been one
  // Of textures made anew with fewer levels: by the MiB each time gave back (up to 1/16, 1/4, 1, more), and how that ended, by the 3D
  // frames since (up to 2, 8, 30, 120, 480, more): finer levels again, no levels at all (storage back or texture gone).
  shrunk[4], shrunk_bytes[4], grew_after[6], went_after[6],
  // g_xn_levels_check, by the same four sizes: of delay_saves only the textures that ended; delay_byte_frames.
  delay_ended[4][4], delay_size_byte_frames[4][4],
  delay_saves[4], delay_byte_frames[4],   // had each waited 8, 30, 120, 480 3D frames: how many had not been needed; bytes held longer x frames
  check_ns; } ExecLevelsStats;   // what counting late_filled and these cost
// late_filled, only with g_xn_levels_check = 1: a part of a level was converted after work had been encoded with rows that
// already gave the level, zeroed and not complete. Once for each level, by how it came: first storage, made anew with finer levels, or
// there before and given to the rows only now. Counted when the part arrives, so what the
// game never loads does not count. Complete: conversions have brought as many blocks as it has.
extern uint32_t g_xn_stage_kept;   // exec_metal.m kept_view_locked: a slot whose old texture is just getting other levels takes another texture without a wait. XNATIVE_STAGE_KEPT=0: the wait
extern uint32_t g_xn_late_black;       // 2: also a row whose texture has no storage and no upload yet; 1; gfx_desc.c lateRowStage: a row whose upload is over but which shows nothing yet is staged over the slot's old texture. 0: it goes in, and older work finds black. XNATIVE_LATE_BLACK, LATE_BLACK
extern uint32_t g_xn_staged_whole;     // 1; exec_metal.m: a staged row never changes to a texture that is complete but whose rows show nothing yet. 0: it does, and is black until queue 0 is next. XNATIVE_STAGED_WHOLE, STAGED_WHOLE
// 1; exec_metal.m t_stage_view_row: a row whose own change still runs is not staged (xn_same_staged.h, xnRowOwnChange). 0: it is, and that change
// undoes the staging. XNATIVE_STAGE_BUSY_ROW, STAGE_BUSY_ROW
extern uint32_t g_xn_stage_busy_row;
extern uint32_t g_xn_levels_check;
extern uint32_t g_xn_choose_fast;   // 0; how a burst of uploads finds the next one that may overtake a waiting draw. 1: it goes on behind those that are still blocked; 2: bits tell apart uploads that share nothing. The answers are the same. XNATIVE_CHOOSE_FAST, CHOOSE_FAST
extern uint32_t g_xn_places_move;   // 1; 0: heaps are not emptied. For a control script (TM_MOVE)
void execPlacesMoveEvery(Exec *, int on);   // tests: a step with every batch of conversions instead of every 3D frame
void execLevelsStats(Exec *, ExecLevelsStats *out);
int execRowsOnlyPending(Exec *, ExecHandle plane0, ExecHandle plane1);   // for tests: may a picture of these planes be finished on the presenter's queue (ROWS_SLEEP 2)?
// The 3D frame since the last call in which exec's thread spent longest on `cleared`: its number then, the time, the textures. 0: none.
// XNATIVE_MEMGATE=1. For one caller: each call starts anew.
int execClearMost(Exec *, uint64_t *f3d, uint64_t *ns, uint64_t *n);
// XNATIVE_MEMGATE=1: is a texture without the part that a left-out conversion would have brought ever bound? Add: from execSetLeftOut's function;
// va, bytes: of the whole texture. Say: one [TM_BOUND] line of sums, and one for each of the `most` textures bound longest.
void execLeftBoundAdd(Exec *, const ExecConvert *, uint64_t va, uint64_t bytes);
void execLeftBoundSay(Exec *, uint32_t most);
void execTypeViewSay(Exec *);   // [TM_TYPE_VIEW], XNATIVE_MEMGATE=1
// In every run: the conversions left out because their pages had gone, by why (XN_GONE_* in src/exec/xn_gone_order.h). [0] must be 0: put before the
// edit that took the page. Then: put behind that edit, which had not run; put when the page had gone; made by the edit; no such edit known. half: the
// same for those that ran without a part. before_map: pages that an older edit mapped after such a conversion. [0] and [4] raise an alarm. taken:
// mapped pages that edits took; table_bytes: the memory that keeps who took them. Returns 1 with XNATIVE_MEMGATE=1.
typedef struct { uint64_t left[5], half[5], before_map, taken, table_bytes; } ExecGoneStats;
int execGoneOrder(Exec *, ExecGoneStats *out);
int execGoneMadeByEdit(const Exec *);   // only in execSetLeftOut's function: did an edit make this conversion when it ran?
// Textures bound while they show a stand-in, in every run (xn_no_storage.h): one [NO_STORAGE] line of sums, one for each of the `most`
// bound most often, and the [WATCHED_DRAWS] lines.
void execNoStorageSay(Exec *, uint32_t most);
// The storage behind a texture goes back; the handle and its rows stay, and the rows show the stand-in. The
// caller knows that nothing names it and that all work which could read its rows has ended. 1 = it has none now; 0 = not now:
// a patch of a row or work with the texture is under way. Metal's objects go when all work queued by now has ended.
int  execStorageRelease(Exec *, ExecHandle);
// bytes[i] = physical bytes behind h[i], 0 for a texture with no storage of its own. No coherence lock held.
void execTexturePhysBytes(Exec *e, const ExecHandle *h, uint32_t n, uint64_t *bytes);
void execResetScalers(void);
#define EXEC_SCALE_METALFX_PRESENT (1u << 0)
#define EXEC_SCALE_METALFX_SPATIAL (1u << 1)
#define EXEC_SCALE_FRAME_GEN       (1u << 2)
#define EXEC_SCALE_FG_TITLES       (1u << 3) // Separate scene-space title cards on split Series X output.
#define EXEC_SCALE_FSR4            (1u << 4)
void execSetScaleFlags(Exec *, uint32_t flags);
int  execSetFrameGenLive(Exec *, uint32_t flags);   // after execSetScaleFlags, before the first submit: g_xn_frame_gen (xn_picture.h) switches it from now on. 0: this Mac cannot
#define EXEC_FSR4_MODE_LITE        0 // 4.1.2 INT8 Lite full-grid (supports XNATIVE_FSR4_PIXEL_FIX=1)
#define EXEC_FSR4_MODE_LITE_RG     1 // 4.1.2 INT8 Lite reduced-grid (default)
#define EXEC_FSR4_MODE_FULL        2 // 4.1.1 Full full-grid (exact-fast)
#define EXEC_FSR4_MODE_FULL_RG     3 // 4.1.1 Full reduced-grid (exact-fast)
// Configure before the first submit. A NULL root selects the compiled path.
// mode is EXEC_FSR4_MODE_* (0=lite, 1=lite-rg, 2=full, 3=full-rg).
void execConfigureFsr4(Exec *, const char *root, int mode);
// Optional startup hint. Call only after configuration and before the first submit.
void execPrewarmFsr4(Exec *, uint32_t rw, uint32_t rh, uint32_t uw, uint32_t uh);
ExecHandle execTextureView(Exec *, ExecHandle of, uint32_t format, uint32_t level, uint32_t levels, uint32_t slice, uint32_t slices);
ExecHandle execTextureViewTyped(Exec *, ExecHandle of, uint32_t format, uint32_t type, uint32_t level, uint32_t levels, uint32_t slice, uint32_t slices);
void *execTextureNative(ExecHandle);
uint32_t execTextureUsage(ExecHandle);
// The MTLPixelFormat of the storage behind a handle (a view's parent storage; 0 = not a texture).
uint32_t execTextureFormat(ExecHandle);
// What the rows of a texture show of a level: 0 the stand-in (it has no storage, or no level that may be seen), 1 other levels, 2 the level.
// The executor's thread; only for counting.
uint32_t execTextureShows(ExecHandle, uint32_t level);
// `fn` is told of every conversion left out because its pages are gone (EXEC_CONV_P5_LEAVE), on the executor's thread, in every run. Set it before the first one.
void execSetLeftOut(Exec *, void (*fn)(void *ctx, const ExecConvert *), void *ctx);
// Nonzero when 64-bit texture atomics (ulong atomic_max/min on RG32Uint/Sint + ShaderAtomic) run (Apple9+).
int execSupportsAtomic64(Exec *);
int execTextureEnsureUsage(Exec *, ExecHandle, uint32_t add_usage);

void execRelease(Exec *, ExecHandle, uint64_t after_ticket);
void execReleaseAfterQueued(Exec *, ExecHandle);
// xn_road_form.inc (SMOOTH_ROAD without a shader pack): `run` makes the form of pipeline h and ends with execRoadForm; it is called on a thread of its own when the row first asks. 0: not taken, `arg` stays the caller's.
int execRoadLater(ExecHandle h, void (*run)(void *), void *arg);
int execRoadForm(Exec *, ExecHandle h, const void *lib, size_t bytes, const uint32_t group[3], uint32_t simd, char why[160]);
// exec_form_facts.inc: gives compute pipeline h its second form, which runs where the shader's line in form_facts.tsv holds. May take long: for a thread nobody waits for. 0: refused, see why.
int execPipelineSecondForm(Exec *, ExecHandle h, uint64_t guest, const void *lib, size_t bytes, const uint32_t group[3], uint32_t simd, char why[160]);
void execFormCounts(uint64_t guest, uint64_t out[6]);   // exec_form_facts.inc
int execViewRow(Exec *, uint32_t row, uint32_t generation, ExecHandle read, ExecHandle write, uint32_t word1, uint32_t word3);
ExecErr execSamplerRow(Exec *, uint32_t row, const uint32_t sampler_words[4], char why[96]);
void execRowRelease(Exec *, uint32_t row, uint64_t after_ticket);
void execRowReleaseAfterQueued(Exec *, uint32_t row);
void execRowReleaseAfterQueuedGen(Exec *, uint32_t row, uint32_t generation);
typedef void (*ExecRowFreedFn)(void *ctx, uint32_t row, uint32_t generation);
void execSetRowFreed(Exec *, ExecRowFreedFn fn, void *ctx);
int execRowFree(Exec *, uint32_t row);

typedef enum {
  EXEC_QUEUE_DIRECT = 0,
  EXEC_QUEUE_COMPUTE = 1,
  EXEC_QUEUE_COPY = 2
} ExecQueueType;
void execSetQueueType(Exec *, uint32_t queue, ExecQueueType type);

uint64_t execSubmit(Exec *, uint32_t queue, ExecStream *);
void execBatchBegin(Exec *);
void execBatchEnd(Exec *);
int execMapSync(Exec *, const ExecMap *maps, uint32_t nmaps, const uint32_t *pages, uint32_t npages);
int execMapAsync(Exec *, const ExecMap *maps, uint32_t nmaps, const uint32_t *pages, uint32_t npages, void (*done)(void *), void *ctx);
void execConvert(Exec *, const GpuConvertJob *jobs, uint32_t n);
typedef void (*ExecConvertCommitFn)(void *ctx, uint64_t ticket);
void execConvertAsync(Exec *, const GpuConvertJob *jobs, uint32_t n, ExecConvertCommitFn on_commit, void *ctx);
// Host bytes for guest [va, va + bytes): what a host-to-guest job with src_kind GPU_CONV_SRC_BEFORE compares against.
typedef struct { uint64_t va, bytes; const void *host; } ExecBefore;
// For a pure readback the returned completion ticket can exceed execEnded().
// Only the requested exports are ready. Never use it as a retirement frontier.
uint64_t execConvertSync(Exec *, const GpuConvertJob *jobs, uint32_t n);
// A readback for one CPU fault that waits only for its producers. As execConvertSync, for a pure host-to-guest readback where every tracked GPU write
// to the jobs' storages is in an item with arrival <= scope->epoch (execArrivalEpoch, read after the writer was put). With three hardware queues and
// no fallback it runs on HW2 and waits only for: in-flight tickets holding an item with arrival <= epoch, in-flight converts on the same VA or
// texture, the textures' last encoding ticket, and the last page-edit ticket.
// Fallbacks to execConvertSync (counted): flags UNKNOWN (unstamped / poisoned / removed storage, epoch 0), ALIAS (a storage that shares bytes of a
// page is GPU-dirty with no epoch), ALIAS_MEM (a job's guest range is outside mem or has a page with no GPU backing); any job that is not a plain
// to_title, a lazy / dematerialized texture, an uncommitted conflicting convert, or no free HW2 lane (single queue, serial / max barriers, global
// sync pending).
// A texture writable through a bindless UAV (ever_written, on it or its parent) is no fallback: any guest shader op may write it through a view row,
// and that is marked only when the ticket ends, so the readback also waits for EVERY in-flight ticket that encoded a PASS, DISPATCH or LIST op. A
// ticket with none runs no guest shader and reaches a texture only by handle or as a convert, both waited for above.
// ALIAS_VA is not a fallback: the jobs' physical bytes are also reached through another guest VA (mem refs > 1, or a co-page storage at another VA
// page), so the readback also waits for EVERY in-flight convert, whose VA-overlap test cannot see the alias. Raw GPU writes need nothing more: the
// coherence stamps them by physical page. Two MTLBuffers over one page are no hazard: every cross-queue wait already takes Device|ResourceAlias
// visibility (exec_metal t_begin).
// *out_scoped (optional): 1 when the scoped HW2 lane was used.
enum { EXEC_RB_UNKNOWN = 1u, EXEC_RB_ALIAS = 2u, EXEC_RB_ALIAS_VA = 8u, EXEC_RB_ALIAS_MEM = 16u };
typedef struct { uint64_t epoch; uint32_t flags, pad; } ExecRbScope;
uint64_t execConvertSyncScoped(Exec *, const GpuConvertJob *jobs, uint32_t n, const ExecRbScope *scope, int *out_scoped);
// SharedLinear: a 2D texture whose bytes ARE guest memory, made with newTextureWithDescriptor:offset:bytesPerRow: over mem's MemLinearBinding of [va,
// va + bytes) (pitch: the guest row pitch). Shared storage, untracked, 1 level / slice / sample; usage = execSharedLinUsage(format), the widest set
// from the start, and x->usage must lie inside it. 0 and *rej = EXEC_SL_REJ_* when not possible (the caller makes a private copy). The lease is given
// back once the last object naming it (the texture or a view) is dropped and the GPU is past it. execTextureSharedDetach swaps it to a private
// texture (a copy in GPU order; the coherence flipped it first). A usage outside the set calls the hooks: flip (the coherence stops treating it as
// SharedLinear) before the swap, done (swapped 1/0) after.
enum { EXEC_SL_REJ_DESC = 1u, EXEC_SL_REJ_FORMAT = 2u, EXEC_SL_REJ_USAGE = 3u, EXEC_SL_REJ_ALIGN = 4u, EXEC_SL_REJ_MEM = 5u,
       EXEC_SL_REJ_MTL = 6u };
enum { EXEC_SL_CREATED = 0, EXEC_SL_REJ_DESC_N, EXEC_SL_REJ_FORMAT_N, EXEC_SL_REJ_USAGE_N, EXEC_SL_REJ_ALIGN_N, EXEC_SL_REJ_MEM_N,
       EXEC_SL_REJ_MTL_N, EXEC_SL_LEASES_ACQ, EXEC_SL_LEASES_REL, EXEC_SL_TO_PRIVATE, EXEC_SL_TO_PRIVATE_FAIL,
       EXEC_SL_UPGRADE_TO_PRIVATE, EXEC_SL_UPGRADE_REFUSED,
       // UAV-dirty slots taken when needed: tickets that needed none / took one / found none free (overflow: global bitset)
       EXEC_SL_SLOT_NONE, EXEC_SL_SLOT_ACQ, EXEC_SL_SLOT_OVERFLOW, EXEC_SL_NSTATS };
typedef struct { uint64_t n[EXEC_SL_NSTATS]; uint64_t rej_mem[8]; } ExecSharedLinStats;
typedef uint32_t (*ExecSlFlipFn)(void *ctx, ExecHandle texture);
typedef void (*ExecSlDoneFn)(void *ctx, ExecHandle texture, int swapped);
uint32_t execSharedLinUsage(uint32_t metal_format);
ExecHandle execTextureShared(Exec *, const ExecTextureDesc *, uint64_t va, uint64_t pitch, uint64_t bytes, uint32_t *rej);
int execTextureSharedDetach(Exec *, ExecHandle);
int execTextureIsShared(ExecHandle);
void execSetSharedLinHooks(Exec *, ExecSlFlipFn flip, ExecSlDoneFn done, void *ctx);
void execSharedLinStats(Exec *, ExecSharedLinStats *out);
// [BUBBLE_PACE], the limit of XN_PACE_FINISH_GONE_CAP on each call of execFinish: calls that hit it and re-posted, ready nodes left to a re-post
// (summed), most nodes in one call, the limit in effect.
void execFinishGoneStats(Exec *, uint64_t out[4]);
// Waits for exactly the work that a CPU access to a SharedLinear texture depends on (no job, no GPU work, never on the exec thread). tex[0..n): the
// storages' exec handles; epoch/flags: the coherence's scope (xn_coh_readback_scope; epoch 0 or UNKNOWN/ALIAS/ALIAS_MEM: every in-flight ticket).
// Waits (1) for every unheld queued / open item with arrival <= epoch to commit (a writer put but not yet in a ticket), then (2) for each in-flight
// ticket that may hold a producer (see exec.c). EXEC_PW_READERS: also for every in-flight guest-shader ticket and the textures' last users (a CPU
// write over bytes a GPU reader may still sample). Returns 1 (all waited tickets succeeded), 0 (one failed or was recovered: the bytes are
// uncertain), -1 (device dead / exec thread).
enum { EXEC_PW_READERS = 1u };
typedef struct {
  uint64_t hw_ticket[3];   // the per-HW-queue frontier waited (the highest waited ticket on HW0/HW1/HW2; 0: none)
  uint64_t unassigned;     // the highest waited ticket not yet on a HW queue
  uint32_t ntickets;       // in-flight tickets in the frontier
  uint32_t held_skip;      // queues with an item <= epoch held behind an unmet fence / label wait (not waited)
  uint32_t precommit;      // rounds waited for queued / open items <= epoch to commit
  // In-flight tickets by the rule that first wanted them (unknown scope counts as epoch).
  uint32_t n_epoch, n_uav_extra;
  uint8_t waited, failed, dead, fallback;   // fallback: 1 unknown scope (all in flight), 2 exec thread
} ExecProducerWait;
typedef struct { ExecHandle texture; uint32_t pad; uint64_t va, bytes; } ExecPwTarget;   // a storage and its guest bytes
int execProducerWait(Exec *, const ExecPwTarget *targets, uint32_t n, uint64_t epoch, uint32_t flags, uint32_t mode,
                     ExecProducerWait *out);
// Binds refused only because a conversion into guest memory was encoded over a descriptor and the GPU has not ended it: how many went to
// the fallback pipeline, how many draws and dispatches were left out, the time in which exec waited for a pipeline to be built, and the time the notes take.
typedef struct { uint64_t binds, fell_back, left_out, build_ns, notes, note_ns, overflows; } ExecNbBacks;
ExecNbBacks execNbBacks(void);
// The arrival counter (lock-free): every item put so far has arrival <= the value returned.
uint64_t execArrivalEpoch(Exec *);
// Where the submission that exec is running stands among all work, 0 while it runs anything else. Every conversion put before it
// has been encoded by then (its edge to MAINT), so what is still queued comes after it.
uint64_t execDrawArrival(Exec *);
// The last ticket committed that has shaders of the game, 0: none yet.
uint64_t execLastShaderTicket(Exec *);
// Everything that arrived up to this position has been encoded, its page edits applied. It need not have ended on the GPU.
uint64_t execExecutedArrival(Exec *);
// 1 while a fence or label wait is queued on `queue`: what was queued behind it may run after work queued later elsewhere.
int execQueueWaits(Exec *, uint32_t queue);
// The highest arrival dequeued by ticket t's commit (>= the arrival of every item encoded into t; 0 = unknown).
uint64_t execTicketArrivalHi(Exec *, uint64_t ticket);
uint64_t execTicketArrivalLo(Exec *, uint64_t ticket);   // tk_lo, 0 = unknown
// Stamp for rows drained from the GLOBAL uavDirty bitset (read after the drain): the max tk_max over every committed ticket.
uint64_t execDrainStampCommitted(Exec *);
// Drain ticket t's own UAV-dirty slot (rows stamped tk_max[t]); *noslot = 1 when t has none. max == 0 releases the slot (its bits move to the global
// bitset). execRbSlotNote: one gfxEnded drain's outcome (counters).
uint32_t execDrainUavDirtyTicket(Exec *, uint64_t t, uint32_t *rows, uint32_t max, int *noslot);
void execRbSlotNote(Exec *, int noslot, int global_extra);
// Flush the open batch (if any) and wait until every ticket committed or open at the call has ended. Returns that
// ticket (0: no ticket yet, called on the exec thread itself (never waits), or exec dead).
uint64_t execWaitAllCommitted(Exec *);
typedef struct {
  uint64_t requests, scoped, hw2;                                 // scoped readbacks asked / taken / committed on HW2
  uint64_t fallback_unknown, fallback_alias, fallback_shape,
           fallback_pending, fallback_lane;                        // why a request took the all-HW path
  uint64_t waited_tickets, wait_saved_tickets;                     // in-flight tickets waited on / skipped vs all-HW
  uint64_t req_empty;                                              // scoped requests with nothing in flight to wait on
  // fallback_alias split by source (EXEC_RB_ALIAS: coherence; EXEC_RB_ALIAS_MEM: mem); a request with both counts in both. alias_va: requests that
  // reached the scoped lane with EXEC_RB_ALIAS_VA (all converts).
  uint64_t fallback_alias_coh, fallback_alias_mem, alias_va;
  // Requests with a job texture that a bindless UAV can write. uav_scoped: such requests that took the scoped lane; _obj/_parent by where
  // ever_written was set: the job's texture itself, or only its parent. uav_waited_tickets: in-flight shader tickets waited only for the UAV rule;
  // uav_saved_tickets: in-flight tickets of those requests not waited (no shader op).
  uint64_t uav_scoped, uav_scoped_obj, uav_scoped_parent,
           uav_waited_tickets, uav_saved_tickets;
  // In-flight HW tickets admitted to a scoped request's wait set, per branch (a ticket admitted by two branches counts in both): add_epoch (tk_lo <=
  // rb_epoch), add_uav (UAV rule), add_conv (an overlapping / same-texture / alias convert), add_last_used (a job texture's last_used_ticket).
  // uav_skipped_notexw: in-flight shader tickets the UAV rule skipped because they run no texture-writing program.
  uint64_t rb_add_epoch, rb_add_uav, rb_add_conv, rb_add_last_used, uav_skipped_notexw;
  // gfxEnded drains: the ticket's own UAV-dirty slot (rb_slot_ok: rows stamped tk_max[T]) / NOSLOT (the global bitset only); rb_slot_global_extra: an
  // own-slot drain that also found rows in the global bitset.
  uint64_t rb_slot_ok, rb_slot_noslot, rb_slot_global_extra;
  // Export tickets committed before a run of page edits (ExecConfig.premap) and their jobs; premap_failed: such a ticket could not be opened / its
  // jobs refused (the GPU-only bytes of those parts are lost).
  uint64_t premap_tickets, premap_jobs, premap_failed;
} ExecRbStats;
void execRbStats(Exec *, ExecRbStats *out);
// Compact [RB_SCOPED] run totals so far into out (the heartbeat's [RB hb]); its length.
size_t execRbHbLine(Exec *, char *out, size_t max);
void execRbReport(Exec *, const char *why);                        // [RB_SCOPED] (and [P2_BUBBLE]) totals, printed once
// Idle stretches of HW0 between submissions. A MAPS-queue page-edit ticket whose edits only map pages at addresses with no GPU mapping (no unmap, no
// remap of a live page) does not drain every hardware queue into HW0 before the edit; it waits for what any HW0 submit waits for: its queue, global
// publishes, MAINT. The drain exists for edits that change what in-flight work on another queue may reach, and a fresh address reaches nothing in
// flight (mem itself drains HW0 only for live remaps). Conversion jobs of such a run go to a ticket of their own that waits for all queues. The other
// counters only measure (see execP2Report).
// map_jobs_narrow_why slots: the UP_SUB_* sub-reasons (exec.c; static-asserted to fit), then 3 extra.
// Why an EXEC_MAPS_VA_FREE run kept the drain: MODE (single HW, xnrec, map tap, max barriers, serial), SHAPE (a page that is not an unmap:
// never from execMapAsyncVaFree), REQ (map_live_req: an overlapping convert / raw writer unstamped or not yet on a HW queue).
enum { EXEC_MLN_WHY_MODE = 0, EXEC_MLN_WHY_SHAPE, EXEC_MLN_WHY_REQ, EXEC_MLN_WHY_N };
// Why a held guest unmap went to MAPS without EXEC_MAPS_EPOCH (execMapsEpochNote): PATIENCE (3 presents without the epoch met), CONFLICT (a later map
// / decommit / release / page free / title-queue map overlapped it before its epoch was met), EXIT (exit drain, stopping, exec dead), FULL (64 held,
// or the MAPS budget would block).
enum { EXEC_MEP_WHY_PATIENCE = 0, EXEC_MEP_WHY_CONFLICT, EXEC_MEP_WHY_EXIT, EXEC_MEP_WHY_FULL, EXEC_MEP_WHY_N };
enum { EXEC_P2_NARROW_WHY_SUBS = 24, EXEC_P2_NARROW_WHY_SRC_GPU = EXEC_P2_NARROW_WHY_SUBS,
       EXEC_P2_NARROW_WHY_STAGED, EXEC_P2_NARROW_WHY_OTHER, EXEC_P2_NARROW_WHY_N };
typedef struct {
  uint64_t map_tickets;          // page-edit tickets opened by a map run
  uint64_t map_narrowed;         // ... that skipped the all-HW pre-edit drain (fresh maps: MAPS, and title queues)
  uint64_t map_fallback_live;    // ... kept the drain: a page unmaps or replaces a live GPU mapping (or is a no-op)
  uint64_t map_fallback_mode;    // ... kept the drain: title-queue map, single HW, xnrec, serial
  uint64_t map_jobs_split;       // narrowed runs whose conversion jobs opened a separate all-HW ticket
  uint64_t map_peer_skipped;     // peer HW queues with work in flight that a narrowed edit ticket did not wait on
  uint64_t map_empty;            // map tickets committed with no conversion job (no GPU work beyond the edits)
  uint64_t edit_sync_req;        // HW1/HW2 tickets begun while the last page-edit ticket was in flight
  uint64_t edit_sync_new;        // ... carrying an edit ticket this HW queue had not waited on yet (<= 1 emitted wait each)
  uint64_t edit_sync_sole;       // ... of those, the edit ticket alone set the HW0 value waited on
  uint64_t label_fallback;       // WAIT_LABEL with no known in-flight writer: waits on every in-flight HW queue
  uint64_t label_fallback_hw;    // ... HW queues added by it beyond the waiting queue's own sync
  uint64_t staged_joins;         // staged view-row publication micro-tickets (all-HW join, by design)
  uint64_t staged_joins_busy;    // ... begun while another HW queue had work in flight
  // Fresh-map runs on a title queue (q < MAPS) narrowed like MAPS ones; their edit ticket commits at once, so the stream's later ops begin a new
  // ticket with their own full wait.
  uint64_t map_narrowed_tq;
  // Live (unmap / remap) title-queue map runs whose pre-edit drain waited only on the queue's own request plus the in-flight converts / raw writers
  // overlapping the edited ranges; map_live_fb: such runs that fell back to the all-HW drain (an overlapping writer unstamped or not yet on a HW
  // queue).
  uint64_t map_narrowed_live, map_live_fb;
  // A split conversion-jobs ticket of a narrowed map run whose jobs up_scoped_req proved (in-flight consumers / writers of every host and source byte
  // tracked): it joins HW0 FIFO plus only the queues of those tickets (map_jobs_narrow), else every HW queue (map_jobs_narrow_fb). Later job chunks
  // of a narrowed ticket are re-proved: one with a wait outside the ticket's opens a new ticket (map_jobs_resplit). map_jobs_hw_skipped: peer HW
  // queues with work in flight a narrowed jobs ticket did not wait on.
  uint64_t map_jobs_narrow, map_jobs_narrow_fb, map_jobs_resplit, map_jobs_hw_skipped;
  // map_jobs_narrow_fb by refusal: [0, EXEC_P2_NARROW_WHY_SUBS) the up_scoped_req sub-reason (exec.c UP_SUB_*), then src_gpu (UP_FB_SRC_GPU), staged
  // (ready staged views), other. Printed as map_jobs_narrow_why=(...) in [P2_BUBBLE].
  uint64_t map_jobs_narrow_why[EXEC_P2_NARROW_WHY_N];
  // map_jobs_narrow runs whose host texture is bindless-reachable (a published row, ever written, UAV / RT usage) and that were narrowed by waiting
  // on every in-flight guest-shader ticket off HW0 (tk_shd) instead of refusing; map_jobs_vis_tk: those shader tickets (summed over the runs).
  uint64_t map_jobs_narrow_vis, map_jobs_vis_tk;
  // Diagnostic only: MAPS live runs left on the all-HW drain for which the exact wait (map_live_req) was computable (maps_live_shadow_ok), and the
  // in-flight HW1+ tickets that wait would not have joined (maps_live_shadow_skip).
  uint64_t maps_live_shadow_ok, maps_live_shadow_skip;
  // MAPS live runs of an EXEC_MAPS_VA_FREE stream whose pre-edit drain waited only on map_live_req (maps_live_narrow) and the in-flight HW1+ tickets
  // it did not join (maps_live_narrow_skip); such runs that kept the all-HW drain (maps_live_narrow_fb, by maps_live_narrow_why[EXEC_MLN_WHY_*]);
  // live MAPS runs without that flag (maps_live_noprov: title paths, remaps). gfx side: unmap requests sent with it (maps_va_free_proven) / without
  // it because a GfxSubmit in flight at free time had not retired within gfx's patience (maps_va_free_unproven).
  uint64_t maps_live_narrow, maps_live_narrow_fb, maps_live_narrow_skip, maps_live_noprov;
  uint64_t maps_live_narrow_why[EXEC_MLN_WHY_N];
  uint64_t maps_va_free_proven, maps_va_free_unproven;
  // XNATIVE_MAPS_EPOCH_HOLD: MAPS live runs of an EXEC_MAPS_EPOCH stream that narrowed (maps_epoch_narrow, also counted in maps_live_narrow); held
  // unmaps sent with the flag (maps_epoch_proven) / without it (maps_epoch_unproven[EXEC_MEP_WHY_*]: the all-HW drain); the longest hold (ns, call to
  // MAPS submit).
  uint64_t maps_epoch_narrow, maps_epoch_proven, maps_epoch_unproven[EXEC_MEP_WHY_N], maps_epoch_hold_ns_max;
  // Precise hw0 wait on narrowed live remaps. precise_hw0_qtype[0..3]: direct(0), compute(1), copy/other(2), MAPS(3). precise_hw0_gap_hist[0..5]:
  // bound_gap = last_committed_hw0 - hw0_wait_ev in {0, 1..2, 3..8, 9..32, 33..128, >128}.
  uint64_t precise_hw0_skip, precise_hw0_wait, full_turn_drain;
  uint64_t precise_hw0_qtype[4];
  uint64_t precise_hw0_gap_sum, precise_hw0_gap_cnt, precise_hw0_gap_hist[6];
} ExecP2Stats;
void execP2Stats(Exec *, ExecP2Stats *out);
// The H ring, made once (shared, resident; NULL: refused), and an H probe on MAINT (background scope: its failure fails no fence and no submit).
// Every job is host texture -> guest layout with src_kind GPU_CONV_SRC_H; job k snapshots guest [va, va + bytes) into the ring at dst[k].before_off
// and converts the texture into dst[k].after_off (which starts as the snapshot). Guest memory is never written. on_commit gets the ticket (0:
// refused). left_out: set to 1, before the ticket is committed, when the texture has not got that level or nothing filled it: nothing was converted.
// May be NULL.
typedef struct { uint64_t before_off, after_off; uint8_t *left_out; } ExecHDst;
// The H job's src_kind: next in gpu_abi.h's GPU_CONV_SRC_* family (0..3). It is defined here because gpu_abi.h is part of the gpuc build id
// (GPUC_ALL), so a change there would discard every cached shader, and no shader reads src_kind.
enum { GPU_CONV_SRC_H = 4 };
void *execHRing(Exec *, uint64_t bytes);
void execConvertHOnQueue(Exec *, uint32_t queue, const GpuConvertJob *jobs, const ExecHDst *dst, uint32_t n, ExecConvertCommitFn on_commit, void *ctx);
void execHInspectTex(Exec *, ExecHandle h, char *buf, uint32_t cap);
// Also for the ticket that is still open: exec commits it, even while another thread has a batch open (execBatchBegin).
void execWaitTicket(Exec *, uint64_t ticket);
void execKernels(Exec *, const char *metal_source);
ExecFence *execFence(Exec *, uint64_t *cell);
void execSignal(Exec *, uint32_t queue, ExecFence *, uint64_t value);
void execWait(Exec *, uint32_t queue, ExecFence *, uint64_t value);
void execWaitLabel(Exec *, uint32_t queue, uint64_t va, uint32_t bytes, uint64_t value);
void execWaitLabelPred(Exec *, uint32_t queue, uint64_t va, uint32_t bytes,
                       uint64_t mask, ExecCmp cmp, uint64_t value);
void execPresent(Exec *, uint32_t queue, ExecHandle image, const int32_t src[4], uint32_t interval_us, uint64_t token);
typedef void (*ExecPresentReleaseFn)(void *release_ctx);
typedef void (*ExecPresentSinkFn)(void *ctx, void *mtl_tex, uint64_t frame_no,
                                  ExecPresentReleaseFn release_fn, void *release_ctx);
typedef void (*ExecPresentPairSinkFn)(void *ctx, void *interp_mtl_tex, void *real_mtl_tex,
                                      uint64_t frame_no, uint64_t real_frame_ns,
                                      ExecPresentReleaseFn release_fn, void *release_ctx);
typedef void (*ExecPresentSizeFn)(void *ctx, uint32_t *out_w, uint32_t *out_h);
void execSetPresentSink(Exec *, ExecPresentSinkFn sink, ExecPresentSizeFn size_fn, void *ctx);
void execSetPresentPairSink(Exec *, ExecPresentPairSinkFn sink, void *ctx);
void execPresentPlanes(Exec *, uint32_t queue, ExecHandle plane0, ExecHandle plane1, uint64_t frame_no);
void execFenceNotify(ExecFence *, uint64_t value, void (*fn)(void *ctx), void *ctx);
void execFenceSet(ExecFence *, uint64_t value);
void execDrain(Exec *);
// Results of visibility queries: handed to the GPU to write, and left out because the destination has no GPU address.
void execQueryNote(uint64_t written, uint64_t lost);
void execQueryResults(uint64_t *written, uint64_t *lost);
int execWaitIdleNoFault(Exec *, uint64_t timeout_ns);
int execQueueDrainWaits(Exec *, uint32_t queue, uint64_t timeout_ns, int *waited);
void execPoke(Exec *);
void execCacheFlush(Exec *);
// Pipeline cache counters for the log: requests, memory hits, archive hits, cold compiles, failures, shards sealed this session,
// pipelines not saved. 0 if there is no cache.
int execCacheCounters(Exec *, uint64_t out[7]);
// Of out[3] (compiled), the speculative cold compiles (xnProfSpecCompile scope: the idle compute shader prewarm at boot).
uint64_t execCacheSpecCompiled(Exec *);
// Real pipeline compiles (not loads from the cache on disk): under way now, begun this session. No lock.
void execCompiling(uint32_t *now, uint64_t *begun);
// Open MTL4Archives now (count, bytes). 0: no cache.
int execCacheArchiveCounters(Exec *, uint64_t out[2]);

void execStopAt(Exec *, uint32_t queue, uint64_t submission, uint32_t op);
void execResume(Exec *);
// Captures single ops. No effect on the stream while unarmed. pick() runs on exec's thread for each stream while armed; return >= 0 (op index in [0,
// s->nops)) to isolate that single op: exec executes [0, op), drains, calls on_hold(ctx, before=1, ...), executes [op, op+1), drains, calls
// on_hold(ctx, before=0, ...), then resumes [op+1, nops). While inside on_hold, exec is quiescent and execReadTexture() is safe to call from another
// thread (or the hook itself may spawn a helper). To avoid re-entrancy deadlocks on exec's thread, on_hold runs on a dedicated capture callback
// thread while exec sits in hold() servicing READ items (as with execStopAt).
typedef int32_t (*ExecCapturePickFn)(void *ctx, uint32_t queue, uint64_t submission, const ExecStream *s);
typedef void (*ExecCaptureHoldFn)(void *ctx, int before, uint32_t queue, uint64_t submission, uint32_t op, const ExecStream *s);
void execCaptureSet(Exec *, ExecCapturePickFn pick, ExecCaptureHoldFn on_hold, void *ctx);
void execCaptureRetain(Exec *, int enable);   // retain pipeline libs/descs & sampler words for capture
typedef struct {
  uint32_t row, generation, word1, word3;
  ExecHandle read, write;
} ExecRowSnapshot;
typedef struct {
  uint32_t row, w[4];
} ExecSamplerSnapshot;
typedef struct {
  ExecPipelineDesc desc;   // lib pointers valid until execPipelineInfoFree
  uint32_t key32;
} ExecPipelineSnapshot;
typedef struct {
  uint32_t handle, format, type, width, height, depth, levels, slices, samples, usage;
  uint32_t view, parent, base_level, base_slice, lazy;
} ExecTexSnapshot;
uint32_t execCaptureRows(Exec *, ExecRowSnapshot *out, uint32_t max);
uint32_t execCaptureSamplers(Exec *, ExecSamplerSnapshot *out, uint32_t max);
void execCaptureLimits(Exec *, uint32_t *view_rows, uint32_t *sampler_rows);
int execCaptureTex(ExecHandle tex, ExecTexSnapshot *out);
uint32_t execCaptureFormatBytes(uint32_t format, uint32_t plane, uint32_t *block);
int execCapturePipeline(Exec *, ExecHandle pipe, ExecPipelineSnapshot *out);
void execCapturePipelineFree(ExecPipelineSnapshot *snap);
uint32_t execCaptureKey32(ExecHandle pipe);
int execReadTexture(Exec *, ExecHandle, uint32_t level, uint32_t slice, const uint32_t region[6], void *out, size_t bytes);
// Read a specific plane (0=whole, 1=depth, 2=stencil) without creating a texture view or mutating live texture usage.
int execReadTexturePlane(Exec *, ExecHandle, uint32_t level, uint32_t slice, uint32_t plane, const uint32_t region[6], void *out, size_t bytes);
typedef struct {
  uint32_t pass_idx;
  int32_t  slot;       // 0..7 color attachment, 8 depth, -1 extra
  ExecHandle tex;
  uint32_t width, height, level, slice, mtl_format, bpp;
  uint32_t draws, mesh_draws, first_pipe;
  uint64_t row_bytes, image_bytes;
  uint32_t run, copies, late;   // xn_pass_twice.inc
  char tag[48];
} ExecPassSnap;
typedef void (*ExecPassSnapFn)(void *ctx, const ExecPassSnap *snap, const void *pixels);
int  execPassDumpBegin(Exec *e);
int  execPassDumpActive(void);
// xn_pass_twice.inc: draws passes of the next frame again with changed shaders; the answer goes to the log, `fn` gets the pictures that differ.
int  execPassTwiceBegin(Exec *e, uint32_t ask);
void execPassTwiceEnd(Exec *e);
// A pass dump that also has what compute wrote: while nonzero, the lists being recorded mark every texture that leaves UAV access
// (EXEC_OP_LIST with this bit and the texture's handle in "at"), and the executor copies it there if the dump is active.
#define EXEC_LIST_SNAP 0x80000000u
extern _Atomic uint32_t g_exec_snap_marks;
void execPassDumpEnd(Exec *e, ExecPassSnapFn fn, void *ctx);
int  execPassDumpReadTexture(Exec *e, ExecHandle h, const char *tag, ExecPassSnapFn fn, void *ctx);
typedef struct {
  uint64_t tickets, encoders, draws, dispatches, barriers, converts, waits_held, records_over_limit,
           descriptor_faults, dropped_times, commit_gpu_ns,
           converts_left,   // of `converts`: left out, their pages were unmapped (EXEC_CONV_P5_LEAVE)
           converts_half,   // jobs that ran with some of their pages unmapped.
           half_bytes;      // guest bytes of those parts, added up. Never less than what was made again; nothing is taken off
  uint64_t uploads_ahead,   // priority uploads that ran ahead of older work
           uploads_kept;    // that kept their place, because older queued work writes the bytes they read
  uint64_t batch_wakes, batch_wakes_asleep;   // exec woken inside an open batch for a caller that waits; of those, it was asleep
} ExecCounts;
ExecCounts execCount(Exec *);
// The memory of the tickets' commands, since the start. made_again: frames that needed an allocator again. flight: frames whose ticket has not
// ended; flight_sum / tickets: how many on average. first: tickets that got a new allocator, the only ones whose size says what one ticket takes.
typedef struct { uint64_t given_back, given_back_bytes, made_again, flight, flight_most, flight_sum, tickets, first, first_bytes, first_most; } ExecCommandStats;
typedef struct {
  uint64_t mtl_allocated_bytes, mtl_recommended_max_bytes;
  uint64_t ring_shared_pool_bytes, ring_private_pool_bytes;
  uint64_t ring_shared_flight_bytes, ring_private_flight_bytes;
  uint64_t chunks_alloc, chunks_reused, chunks_evicted, chunks_evicted_bytes;
  uint64_t chunks_gone_live, chunks_gone_live_bytes;   // thrown out and not freed yet; XNATIVE_MEMGATE only
  uint64_t frames, frame_command_bytes;                // tickets' frames, and what Metal keeps for their commands
  ExecCommandStats commands;
  uint64_t commands_gone_live, commands_gone_live_bytes;   // given back and not freed yet; XNATIVE_MEMGATE only
  uint64_t live_textures, live_views, live_pipelines, row_swiz_count, kept_count, pd_bytes;
  uint64_t live_tex_bytes, lazy_textures, demat_count, demat_bytes, remat_count, remat_bytes;
  uint64_t committed_ticket, ended_ticket;
  uint64_t ring_shared_pool_cap, ring_private_pool_cap;   // idle chunk pool caps (exec_chunk_pool.h)
} ExecBreakdown;
void execMemStats(Exec *, ExecBreakdown *out);
typedef struct {
  uint32_t tag, row, aux0, aux1;
} ExecTripwireHit;
typedef struct {
  uint32_t view_gen_mismatch;
  uint32_t dummy_tex_sampled;
  uint32_t view_foreign_desc;
  uint32_t uav_write_dropped;
  ExecTripwireHit first[4];
} ExecTripwires;
uint64_t execArrivals(Exec *);
uint64_t execRunningArrival(Exec *);
// Diagnostics for a view row bound to the dummy while its texture was lazy: frames (xnProf3dFrame), tickets, submission
// arrivals at the bind and when the texture was made, and who made it (made_by2 == 1: a page mapping).
typedef struct { uint32_t dummy_f, made_f, dummy_t, made_t, dummy_arr, made_arr; void *made_by, *made_by2; } ExecRowLazy;
int execRowLazyInfo(Exec *, uint32_t row, ExecRowLazy *out);
void execTripwires(Exec *, ExecTripwires *out);
int execIsDead(Exec *);
uint64_t execCommitted(Exec *); // last ticket handed to the GPU
// The newest ticket that may hold state read now: the open (encoding) ticket if any, else the last committed.
uint64_t execRetireTicket(Exec *);
uint64_t execEnded(Exec *);     // last ticket the GPU finished (in order)
// For reports of a stall: why the in-order retire frontier does not advance. next = ended + 1 (the oldest unended ticket), next_state = its flight
// state (0 free, 2 = finished but not yet retired; anything else = in flight), retire_hold = the ticket an on_commit currently holds retire at (0 =
// none). Never blocks for long: if exec's lock stays busy (a wedged holder) it returns relaxed reads and locked = 0.
typedef struct { uint64_t ended, committed, next, retire_hold; uint32_t next_state, next_failed; int locked; } ExecStallProbe;
void execStallProbe(Exec *, ExecStallProbe *out);
// execCommitted and execEnded without a lock: for a watcher that must not wait. committed can be a moment old.
void execProgressPeek(Exec *, uint64_t *committed, uint64_t *ended);
// One-line per-queue event progress (hwN=cur/signaled(last=committed), mem, fsr4, p2, show) for stall / GPU-error reports. Lock-free. Returns the
// length written ("" and 0 when the device has none).
size_t execQueueProgress(Exec *, char *buf, size_t cap);
// Ticket t's progress on the CPU side (state, the queue waits its commit emitted against their events' current values ('*' = still blocked), commit /
// completion ages, command buffers, in-stream write-back flushes, AS builds) and its op summary; lock-free racy reads, for stall / GPU-error reports.
// Returns the length.
size_t execTicketCrumb(Exec *, uint64_t t, char *out, size_t max);
// XNATIVE_STALL_LOOK=1: what a ticket that hangs has done so far, pass by pass, and the sizes it reads from memory (exec_stall_look.inc). Can wait for the driver: not on a thread that must go on.
void execStallLook(uint64_t ticket, const char *when);
// The earliest ticket the GPU reported failed (0 = none yet).
uint64_t execFirstFailedTicket(Exec *);
void execFault(Exec *, const char *name, const char *format, ...) __attribute__((format(printf, 3, 4)));
uint32_t execDrainUavDirty(Exec *, uint32_t *rows, uint32_t max);
void execInvalidateRt(Exec *, uint64_t va, uint64_t bytes);
void execFreedRt(Exec *, uint64_t va, uint64_t bytes);   // any thread: the title freed the ray structure at va (bytes 0), or took back this range of its streaming pool
typedef struct { uint32_t queue, first_op, ops; uint64_t submission; double begin, end; } ExecTime;
uint32_t execTimes(Exec *, ExecTime *out, uint32_t max);
size_t execDescribe(Exec *, char *out, size_t max);

#ifdef __cplusplus
}
#endif
#endif
