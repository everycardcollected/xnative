// gpu: guest GPU code (RDNA2) to Metal. The contract is CONTRACT.md beside this file.
#ifndef FULL_GPU_H
#define FULL_GPU_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
enum { GPU_VERSION = 1 };
typedef enum { GPU_OK, GPU_REFUSED, GPU_BAD } gpuErr;
typedef enum { GPU_COMPUTE, GPU_VERTEX, GPU_PIXEL, GPU_MESH, GPU_AMPLIFICATION, GPU_GEOMETRY, GPU_HULL, GPU_DOMAIN } gpuStage;

// What the hardware would be told. Everything the meaning of the code depends on is here.
// Where each register starts: a list. SGPR/VGPR not in it: undefined at start (0 in the reference and in checked code).
typedef enum {
  GPU_IN_USER,            // SGPR: user data dword `index` (gpuEnv.user)
  GPU_IN_GROUP_ID,        // SGPR: work group x/y/z (index)
  GPU_IN_GROUP_INFO,      // SGPR: the compute tg_size word (ordered append 0; first wave, waves in group as the ISA lays out)
  GPU_IN_LOCAL_ID,        // VGPR: thread in group x/y/z (index)
  GPU_IN_LOCAL_ID_PACKED, // VGPR: x | y << 10 | z << 20
  GPU_IN_VERTEX_ID,       // VGPR; mesh: the group's number in the draw times `index`, alike in every lane
  GPU_IN_INSTANCE_ID, GPU_IN_PRIM_ID, // VGPR
  GPU_IN_BARY,            // VGPR: index 0 persp sample, 1 centre, 2 centroid, 3 pull model, 4..6 linear; two VGPRs (pull three)
  GPU_IN_POS,             // VGPR: index 0..3 x y z w(1/w) of the pixel
  GPU_IN_FRONT, GPU_IN_ANCILLARY, GPU_IN_COVERAGE, GPU_IN_POS_FIXED,
  GPU_IN_PRIM_MASK,       // SGPR: goes to M0 for interpolation (opaque to the code)
  GPU_IN_MERGED_WAVE,     // SGPR: merged wave info of mesh/geometry front ends (mesh: bits 24 to 27, the wave's number in its group; nothing else is given)
  GPU_IN_CONST            // value `index`
} gpuIn;
typedef struct { uint8_t kind, vgpr, reg, count; uint32_t index; } gpuInit;
enum { GPU_F_WAVE32 = 1, GPU_F_IEEE = 2, GPU_F_DX10_CLAMP = 4, GPU_F_WGP = 8, GPU_F_ORDERED = 16, GPU_F_EARLY_Z = 32,
       GPU_F_STIPPLE = 256,                 // pixel: gpuEnv.dispatch[0] holds the four coverage bits
       GPU_F_RECT = 64,                   // vertex program for a rectangle list, CONTRACT.md "Stages"
       GPU_F_CONSERVATIVE = 512,            // vertex program whose triangles also cover every pixel they only touch, CONTRACT.md "Stages"
       GPU_F_SHORT_PIXEL = 1024,            // pixel program: the converter route with its shorter exact forms (dxil_emit.c, kShortPixelForms)
       GPU_F_CONST_READS = 1u << 26,        // pixel program: try constant reads in the finished library (airreads.h)
       GPU_F_LEAN_GEOMETRY = 2048,          // vertex program: a branch by data format (LEAN_FORMAT, dxil_emit.c); mesh: the higher limit of live values
       GPU_F_SOFT_F64 = 8192,               // compute program: 64-bit float addition in whole numbers on the converter route (LEAN_F64, dxil_emit.c)
       GPU_F_MESH_FORMAT = 4096,            // mesh program: a branch by data format (LEAN_FORMAT), the limit of live values as usual
       GPU_F_QUAD_MESH = 32768,             // mesh program: neighbours in a quad are read with the fixed exchange (LEAN_QUAD_MESH, dxil_emit.c)
       GPU_F_GROUP_LIST = 16384,            // compute program that can take its work from a list (xn_group_list.h)
       GPU_F_HELPERS = 65536,               // pixel program: "does any lane need this" counts helper pixels too (LEAN_HELPERS, dxil_emit.c)
       GPU_F_GRID_LAYERS = 131072,          // vertex program with GPU_F_CONSERVATIVE: every triangle names a layer of its pass (vertex.c gridLayersText)
       GPU_F_ONE_LANE = 2097152,            // mesh or compute program: one console lane a thread, which asks only itself (LEAN_ONE_LANE, dxil_emit.c)
       GPU_F_FORMAT_TABLE = 16777216,       // compute program: buffer formats known only at run time are looked up in a constant table (LEAN_TABLE, dxil_emit.c)
       GPU_F_PROVEN = 4194304,              // compute or pixel program: the shorter forms the translator can prove (kProvenForms, kProvenPixelForms, dxil_emit.c)
       GPU_F_PLAIN_MUL = 524288,            // compute program with GPU_F_ONE_LANE: 0 times infinity is not made 0 (xn_one_lane.h)
       GPU_F_ROUNDS = 8388608,              // compute program: a barrier in a loop that every wave leaves at a time of its own (LEAN_ROUNDS, dxil_emit.c)
       GPU_F_HALF_PAIRS = 33554432,         // pixel program: a number that only carries two 16-bit halves is chosen and joined half by half (dxilSplitHalves, dxil_bc.c)
       GPU_F_ALONE = 1048576,               // mesh program: GPU_F_ONE_LANE as far as alone2.c proves it, with real questions to the wave where it does not; else the usual form
       GPU_F_TEX_FENCE = 262144,            // compute program: the wait between writing an image and reading it back stays (V2_OP_FENCE, dxil_emit.c)
       GPU_F_UNLINKED = 128 };            // mesh: a parameter whose name on the pixel side is not known: a primitive's, one without a usage, one out of its place
typedef struct {
  gpuStage stage;
  const uint32_t *code; uint32_t words;   // first instruction at 0; may hold data behind the last end
  uint32_t forms;                         // compute program: SHADER_FORM_*, mesh program: SHADER_MESH_FORM_*, pixel program: SHADER_PIXEL_FORM_* (shader.h)
  uint32_t flags, float_mode;             // float_mode: MODE[7:0] at start: round 32, round 16/64, denorm 32, denorm 16/64
  uint32_t sgprs, vgprs;
  uint32_t group[3], lds_bytes, scratch_bytes_per_lane;
  const gpuInit *init; uint32_t ninit;
  uint32_t user_words;                    // 0..104
  uint8_t export_format[8]; uint8_t depth_format;       // pixel: SPI_SHADER_COL_FORMAT codes
  struct { uint8_t semantic, flat, linear, sample; } attr[32]; uint32_t nattr;   // pixel inputs, vertex/mesh params
  struct { uint8_t row, mask, vgpr, hi; } vfetch[32]; uint32_t nvfetch;          // vertex fetch shader inputs (s_swappc_b64)
  uint32_t mesh_vertices, mesh_primitives, payload_bytes;
  uint32_t mesh_topology, clip_control;   // mesh: corners of a primitive less one (2: triangles); PA_CL_VS_OUT_CNTL
} gpuProgram;
gpuErr gpuOpen(const void *container, size_t bytes, gpuProgram *out, char why[160]); // gpuClose frees what it points to
void gpuClose(gpuProgram *);

// ---- what compiled code is given: buffer 0 of every stage, this struct in Metal's layout, little endian
typedef struct {
  uint64_t user;                          // GPU address of user_words dwords
  uint64_t window;                        // GPU address of 1024 uint64 (memGpuTable): t = title & (2^40 - 1), host = t + window[t >> 30]
  uint64_t views, samplers;               // GPU addresses of the rows; row 0 is never valid
  uint32_t nviews, nsamplers;
  uint64_t fault;                         // GPU address of gpuFault: the first bad descriptor; exec reads it when it presents
  uint32_t addr_hi[2];                    // high words of 32-bit table bases: resources, samplers (per bound heap)
  uint64_t reserved;                      // was scratch; 0, not read (CONTRACT.md promise 5)
  uint32_t dispatch[3], tag;             // compute and mesh: groups
  uint32_t group_base[3], pad1;
} gpuEnv;
// How a descriptor's words name a row and its generation: GfxImageWords and GfxSamplerWords in layers/gfx/gfx.h.
typedef struct { uint32_t count, tag; uint64_t address; uint32_t words[8]; } gpuFaultOne; // count: atomic. The rest is of the first one: tag:
// gpuEnv.tag then; address: the title address the words were loaded from, 0 where the compiler does not know one
typedef struct { gpuFaultOne image, sampler; } gpuFault;
typedef struct { uint64_t read, write; uint32_t word1, word3, levels, generation; } gpuViewRow;  // read, write: MTLResourceID, 0: none
typedef struct { uint64_t sampler, compare; uint32_t generation, pad[3]; } gpuSamplerRow;
typedef struct {
  uint32_t simd; uint32_t fault_trap; uint32_t compat_fp16_rtz; uint32_t fast_math;
  uint32_t dual_source_blend; uint32_t compact_attrs;
  uint32_t uint_targets; uint32_t sint_targets;
  uint32_t extra_attr_mask;
  uint32_t extra_attr_l_mask;
  uint32_t extra_attr_h_mask;
  uint64_t attr_width_a;
  uint32_t has_vfetch_map;
  uint8_t  vfetch_slot[32];
  uint8_t  vfetch_instanced[32];
  uint32_t vfetch_step[32];
  uint32_t env_resolved;
  uint32_t tg64_mode;      // 0 = auto (high-VGPR fallback), 1 = off, 2 = force on
  uint32_t force_dual;     // 1 = force dual W=2
  uint32_t gpu_tripwires;  // 1 = emit #define XN_GPU_TRIPWIRES 1
  uint32_t disable_hw_rt;  // 1 = disable HW RT loop lowering
  uint32_t rawpages;       // MC2-RAWPAGES (07_RAWPAGES.md): 1 raw reads and writes mark the ticket's page bits; 2 writes only
  uint32_t readthrough;    // MC2-RT-GPU (10_RT_GPU.md): 1 raw reads check the deferred-page bitmap and read through; 2 count only
  // MC2-RT-GPU bisection hooks (tools/gpu/rtice gen only; shaderBuildGpuOptions leaves them 0 = the shipped variant, so
  // no runtime, env or cache key sees them): rx_kinds 0 = every read kind, else RX_K_* bits; [rx_lo, rx_hi) site indices
  // in emission order (rx_hi 0 = all); rx_mode RX_M_* bits change the helper text.
  uint32_t rx_kinds, rx_lo, rx_hi, rx_mode;
  // Rank 1 Phase 4: binding-time native resource specialization (buffer 1 = NativeSlot*).
  uint32_t native_bind;
  const void *variant_proof; // optional const VariantProof * (NULL = general bound)
  // Rank 3: pixel stage live render-target channel mask (4 bits/target RGBA, valid when has_ps_rt_mask != 0).
  uint32_t has_ps_rt_mask;
  uint32_t ps_rt_chan_mask;
  uint32_t no_msc; // 1 = force legacy MSL fallback (internal compiler-error fallback)
  uint32_t rt_native; // 1 = SHADER_OPT_RT_NATIVE, 2 = with SHADER_OPT_RT_BRANCH too (rt.c): ray loops against the Metal scene alone
} gpuOptions;
enum { RX_K_SMEM = 1, RX_K_SBUF = 2, RX_K_MUBUF = 4, RX_K_GLOBAL = 8, RX_K_VFETCH = 16, RX_K_BVH = 32, RX_K_FMT = 64 };  // FMT: formatted loads (g_rx_f*: load_format, typed, vertex fetch)
enum { RX_M_NOVOTE = 1, RX_M_NOSLOW = 2, RX_M_INLINE = 4, RX_M_NOSIMD = 8, RX_M_STUB = 16, RX_M_SLOWSTUB = 32, RX_M_TAG = 64, RX_M_CTX = 128, RX_M_RETVAL = 256, RX_M_FMTCOLD = 512, RX_M_NOEVA = 1024, RX_M_ONEPAGE = 2048, RX_M_ONELOAD = 4096, RX_M_DESC = 8192, RX_M_POISON = 16384 };  // POISON: POISON-COMPARE (XNATIVE_READTHROUGH=poison, 10_RT_GPU.md §14)  // DESC: (v-c), shipped as XNATIVE_READTHROUGH=desc  // TAG: each call line ends /*rx#K*/ (K = its site index); CTX: v/sb/s/bvh helpers take a by-value RxCtx, not constant gpuEnv & (neon V4); RETVAL: the slow path takes and returns its words by value (V2')
typedef struct {
  uint32_t simd, group[3];                // what the pipeline must be made with; simd 0 = any
  uint32_t stores_memory, stores_image, reads_views, reads_samplers, uses_scratch;
  uint32_t targets_written, writes_depth, writes_stencil, writes_coverage, kills;
  uint32_t attr_read_a, attr_read_l, attr_read_h;
  uint64_t attr_width_a;
  uint32_t mesh_vertices, mesh_primitives, mesh_output_bytes, payload_bytes, loops;
  uint32_t wave_split;                    // >1: tg64 split of multi-wave zero-LDS zero-barrier compute group (multiply grid.z)
  // Rank 1 Phase 1: symbolic resource binding plan digest & summary (zeroed when gpuc1 or empty).
  uint8_t  bind_plan_digest[32];
  uint32_t bind_plan_flags;
  uint16_t bind_nslots;
  uint16_t bind_n_static_cb, bind_n_static_view, bind_n_static_samp, bind_n_static_buf;
  uint16_t bind_n_dynamic, bind_n_escaped;
  uint16_t cs_no_1d; // Proven free of 1D/1D-array image ops. Zero includes unknown.
  uint32_t atomic64; // R86-20b-1: emits a 64-bit (ulong) texture atomic; needs Apple9 + RG32Uint/Sint ShaderAtomic backing
  // R86-24b (L2): 1 = every image store / atomic writes through a static, slotted view (BindPlan.img_wr_static; the
  // slot table was extracted whole; MSC: every static WRITE slot has a DX_BIND_UAV). 0 = unknown (gpuc1, dynamic, ...).
  uint32_t img_wr_static;
  // R86-24b (L5): 1 = legacy MSL text of this build: every image store / atomic marks the ticket's RB-1b slot row too
  // (g_mark_uav / v2_mark_uav, env.tag slot field). 0 = MSC (DXIL), a source override, or unknown.
  uint32_t rb_slot_mark;
  uint32_t const_reads;   // Metal text only, before the library check. Never written to the stage cache.
} gpuReflect;
typedef struct {
  uint8_t *lib;
  size_t bytes;
  gpuReflect reflect;
  char why[160];
  void *bind_slots;        // optional owned BindSlotDesc[nbind_slots] (freed by gpuFree)
  uint32_t nbind_slots;
  uint64_t bind_plan_hash;
  void *msc_abi;           // optional owned DxilAbi (Rank 2B DXIL->MSC compute; freed by gpuFree)
  uint32_t msc_abi_bytes;
} gpuResult;
gpuErr gpuTranslateOpts(const gpuProgram *, const gpuOptions *, char **text, size_t *n, gpuReflect *, char why[160]);
gpuErr gpuCompile(const gpuProgram *, const gpuOptions *, gpuResult *);
// The metallib cache key gpuCompile would look up (shaderMetallibKey of the exact text, fingerprint and options), without
// compiling: for key checks over a corpus. fp_hex (may be NULL): that fingerprint's digest, build id included. text/n (may be
// NULL): that text, which the caller frees. r: reflection and why, as gpuCompile; r->lib stays NULL.
int gpucLightBeams(const gpuProgram *);                                   // the light beam shader ca29e9772ae6cf15 (compile.c)
char *gpucLightBeamsText(const char *text, size_t n, size_t *out_n);    // its faster text, the caller frees it; NULL: leave the text alone
char *gpucSlotsConstText(const char *text, size_t n, uint32_t nslots, size_t *out_n);   // SHADER_FORM_SLOTS: the address table as constant memory, the caller frees it; NULL: leave the text alone
gpuErr gpuMetalKey(const gpuProgram *, const gpuOptions *, gpuResult *r, uint8_t key[32], char fp_hex[65], char **text, size_t *n);
void gpuFree(gpuResult *);

// Metal source of the approximate operations, for the reference: `float gpu_rcp(float)` gpu_rsqrt gpu_sqrt gpu_log2
// gpu_exp2 gpu_sin gpu_cos (the last two in the guest's units of 2 pi), and the same with the suffix 16 on half.
const char *gpuApproxSource(void);
// The decoder alone, for the comparison: length in words and the LLVM-style mnemonic without operands; 0 = no instruction.
uint32_t gpuDecode(const uint32_t *code, uint32_t words, char name[48]);
// Offline metallib compiler cache/compile counters: [mem_hits, disk_hits, compiles, failed].
void shaderMetallibCounters(uint64_t out[4]);
#ifdef __cplusplus
}
#endif
#endif
