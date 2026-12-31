// shader.h: C FFI to the native RDNA2 -> Metal AIR compiler (src/shader, Rust).
// Emits Metal AIR consuming buffer 0 = GpuEnv (gpu_abi.h).
#ifndef XNATIVE_SHADER_H
#define XNATIVE_SHADER_H

#include <stddef.h>
#include <stdint.h>
#include "gpu_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

enum { XN_SHADER_VERSION = 1 };

typedef enum {
  SHADER_OK = 0,
  SHADER_REFUSED = 1,
  SHADER_BAD_INPUT = 2,
  SHADER_INTERNAL = 3
} ShaderErr;

typedef enum {
  SHADER_STAGE_COMPUTE = 0,
  SHADER_STAGE_VERTEX = 1,
  SHADER_STAGE_PIXEL = 2,
  SHADER_STAGE_MESH = 3,
  SHADER_STAGE_AMPLIFICATION = 4,
  SHADER_STAGE_UNKNOWN = 255
} ShaderStage;

enum {
  SHADER_OPT_ENGINE_ABI = 1u << 0,      // Emit GpuEnv buffer-0 ABI (production mode)
  SHADER_OPT_COMPAT_FP16_RTZ = 1u << 1, // Strictly for ww8i incumbent comparison config ONLY
  SHADER_OPT_FAULT_TRAP = 1u << 2,      // Record bad/stale descriptor tags into GpuEnv.fault
  SHADER_OPT_FAST_MATH = 1u << 3,       // Opt-in native hardware FP32 math (bypassing noinline g_fp32)
  SHADER_OPT_RECT = 1u << 4,            // Vertex shader for console RECTLIST primitive topology (3->6 verts)
  SHADER_OPT_DUAL_SOURCE_BLEND = 1u << 5, // Pixel shader: emit o0/o1 as [[color(0), index(0/1)]]
  SHADER_OPT_COMPACT_ATTRS = 1u << 6,     // Trim PS/MS stage attributes to exact channel widths & half4 for l/h
  SHADER_OPT_TG64_OFF = 1u << 7,          // Explicitly disable tg64 fallback (XNATIVE_TG64=0)
  SHADER_OPT_TG64_ON = 1u << 8,           // Explicitly force tg64 on mode 0 (XNATIVE_TG64>0)
  SHADER_OPT_FORCE_DUAL = 1u << 9,        // Force dual-lane W=2 Wave64 mode (XNATIVE_FORCE_DUAL)
  SHADER_OPT_GPU_TRIPWIRES = 1u << 10,    // Emit #define XN_GPU_TRIPWIRES 1 in shader preamble
  SHADER_OPT_NO_HW_RT = 1u << 11,         // Disable HW RT loop lowering (XNATIVE_HW_RT_COMPILE=0)
  SHADER_OPT_ENV_RESOLVED = 1u << 12,     // Caller already resolved TG64/FORCE_DUAL/TRIPWIRES/HW_RT into flags
  SHADER_OPT_GPUC_LOOK = 1u << 13,        // GPUC_LOOK override dir active -> bypass stage-cache read/write
  SHADER_OPT_RAWPAGES = 1u << 14,         // MC2-RAWPAGES variant: raw guest accesses mark per-ticket page bits (XNATIVE_RAWPAGES=1)
  SHADER_OPT_RAWPAGES_W = 1u << 15,       // with SHADER_OPT_RAWPAGES: raw WRITES (stores, atomics) only (XNATIVE_RAWPAGES=w)
  SHADER_OPT_READTHROUGH = 1u << 16,      // MC2-RT-GPU variant: raw reads check the deferred-page bitmap (XNATIVE_READTHROUGH=1)
  SHADER_OPT_NO_READTHROUGH = 1u << 17,   // MC2-RT-GPU: retired (was the rt_unchecked fallback; unchecked is now a hard FAIL)
  SHADER_OPT_READTHROUGH_COUNT = 1u << 18, // MC2-RT-GPU measurement variant (XNATIVE_READTHROUGH=count): sites count, no check
  SHADER_OPT_READTHROUGH_INLINE = 1u << 19, // MC2-RT-GPU: the variant with always_inline site helpers (gfx retries a pipeline the
                                           // runtime compiler failed on with it: the probe-proven workaround of the mesh ICE)
  SHADER_OPT_READTHROUGH_DESC = 1u << 20,  // MC2-RT-GPU (v-c, XNATIVE_READTHROUGH=desc): buffer-descriptor-level range check; an
                                           // access through a clean descriptor skips its per-access check
  SHADER_OPT_READTHROUGH_POISON = 1u << 21, // MC2-RT-GPU POISON-COMPARE (XNATIVE_READTHROUGH=poison): sites compare the loaded bits
                                           // with the sentinel; one cold call per cluster (fingerprint: RT_COUNT | RT_DESC)
  SHADER_OPT_NATIVE_BIND = 1u << 22,       // Rank 1: binding-time native resource specialization (buffer 1 = NativeSlot*)
  SHADER_OPT_PS_RT_MASK = 1u << 23,        // Rank 3: ps_rt_chan_mask carries live RGBA channel mask per color target (4 bits/RT)
  SHADER_OPT_STIPPLE = 1u << 24,           // PS variant for nontrivial 2x2 single-sample coverage
  SHADER_OPT_NO_MSC = 1u << 25,            // Internal fallback flag: bypass MSC and emit legacy MSL
  SHADER_OPT_RT_NATIVE = 1u << 26,         // Compute, --hw-rt only: lower every ray loop to a Metal ray query and answer the shader's own
                                           // structure reads from the hit (the guest structure is empty in that mode). Refused unless every loop lowers.
  SHADER_OPT_CONSERVATIVE = 1u << 27,      // Vertex and mesh stage: conservative rasterisation; drawn as EXEC_TOPO_WIDE_LIST / _STRIP (exec.h)
  SHADER_OPT_STIPPLE_EARLY = 1u << 28,     // with SHADER_OPT_STIPPLE: keeps the depth test first where the shader asks for it. Only for a pipeline that writes no depth itself
  SHADER_OPT_ROUNDS = SHADER_OPT_DUAL_SOURCE_BLEND, // Compute stage (the pixel stage's bit, the stage is in the key too): the converter route takes a barrier in a loop that every wave leaves at a time of its own (xn_rounds.h)
  SHADER_OPT_SHORT_PIXEL = 1u << 29,       // Pixel stage: inputs interpolated by hand take the converter route, with its shorter exact forms (xn_short_pixels.h)
  SHADER_OPT_QUAD_MESH = 1u << 29,         // Mesh stage, the same bit: neighbours in a quad are read with the fixed exchange (kXnQuadGround, xn_lean_geometry.h)
  SHADER_OPT_LEAN_GEOMETRY = 1u << 30,     // Vertex and mesh stage: the shorter form for the shaders of xn_lean_geometry.h
  SHADER_OPT_HELPERS = 1u << 30,           // Pixel stage, the same bit: work a neighbour in the quad needs is not skipped for helper pixels (xn_helper_pixels.h)
  SHADER_OPT_TEX_FENCE = 1u << 30,         // Compute stage, the same bit: the converter route keeps the game's wait between writing an image and reading it back (xn_tex_fence.h)
  SHADER_OPT_SOFT_F64 = SHADER_OPT_SHORT_PIXEL, // Compute stage (the pixel stage's bit, the stage is in the key too): the converter route adds 64-bit floats in whole numbers (xn_soft_f64.h)
  SHADER_OPT_ONE_LANE = SHADER_OPT_NO_READTHROUGH, // Compute stage (a retired bit; 1u << 30 is another option there): one console lane a thread (kXnOneLaneCompute, xn_one_lane.h)
  SHADER_OPT_CONST_READS = SHADER_OPT_NO_READTHROUGH, // Pixel stage, same bit. Read tables as constant memory where only our picture mark writes device memory.
  SHADER_OPT_RT_BRANCH = SHADER_OPT_RECT,  // Compute stage (the vertex stage's bit, the stage is in the key too), only with SHADER_OPT_RT_NATIVE, for the shaders of kXnRtBranch: a lane takes the branches and leaves the loops it may for itself (flow.c), a hit is a named value instead of a row in a table (rt_words.c), the turns of a walk stand one after the other (rt_more.c), a sum over the wave is one sum (wave_sum.c)
  SHADER_OPT_PLAIN_MUL = 1u << 27,         // Compute stage, only with SHADER_OPT_ONE_LANE (the bit of CONSERVATIVE): 0 times infinity is not made 0 (kXnPlainMul, xn_one_lane.h)
  SHADER_OPT_FORMAT_TABLE = 1u << 28,      // Compute stage, the bit of STIPPLE_EARLY: a buffer format known only at run time is looked up in a constant table (LEAN_TABLE, dxil_emit.c); asked for by shaderReadsFormats
  SHADER_OPT_PROVEN = 1u << 24,            // Compute stage, the bit of STIPPLE: shorter forms of the same result, each where the translator proves it for the program at hand (kProvenForms, dxil_emit.c)
  SHADER_OPT_MESH_FORMAT = 1u << 31,       // Mesh stage: a branch by data format, without the higher limit of live values (kXnLeanBurnt, xn_lean_geometry.h)
  SHADER_OPT_HALF_PAIRS = 1u << 27,        // Pixel stage, the bit of CONSERVATIVE, only with SHADER_OPT_PROVEN_PIXEL: two halves in one number go their own ways (xn_half_pairs.h)
  SHADER_OPT_PROVEN_PIXEL = 1u << 31,      // Pixel stage, the same bit: what SHADER_OPT_PROVEN is for compute (kProvenPixelForms, dxil_emit.c)
  SHADER_OPT_JOIN_MANY = SHADER_OPT_RECT,  // Pixel stage (the vertex stage's bit, the stage is in the key too): a stretch the program holds many times over runs once at its end, for the programs of kJoinMany (gpuc/compile/join_many.h); asked for by the row in xn_heavy.h
  SHADER_OPT_GROUP_LIST = 1u << 31,        // Compute stage, the same bit: work from a list (xn_group_list.h)
  SHADER_OPT_GRID_LAYERS = 1u << 31,       // Vertex stage, the same bit, only with SHADER_OPT_CONSERVATIVE: every triangle also names a layer of its pass (vertex.c gridLayersText; GRID_LAYERS, xn_grid_layers.inc)
  SHADER_OPT_ALONE = SHADER_OPT_QUAD_MESH | SHADER_OPT_LEAN_GEOMETRY | SHADER_OPT_MESH_FORMAT, // Mesh stage, all three together: one console lane a thread where it is proven (alone2.c)
  SHADER_OPT_ENV_MASK = SHADER_OPT_TG64_OFF | SHADER_OPT_TG64_ON | SHADER_OPT_FORCE_DUAL |
                        SHADER_OPT_GPU_TRIPWIRES | SHADER_OPT_NO_HW_RT | SHADER_OPT_ENV_RESOLVED |
                        SHADER_OPT_GPUC_LOOK | SHADER_OPT_RAWPAGES | SHADER_OPT_RAWPAGES_W | SHADER_OPT_READTHROUGH |
                        SHADER_OPT_READTHROUGH_COUNT | SHADER_OPT_READTHROUGH_DESC | SHADER_OPT_READTHROUGH_POISON
};
// Passes of the translator for a compute program, beside its options: ShaderCompileOpts.target_uint_mask, so each is in the cache key. Asked for by the rows of xn_heavy.h only.
enum {
  SHADER_FORM_RT_ONE_BY_ONE = 1u << 0,     // with SHADER_OPT_RT_NATIVE: a ray that ends with its first accepted hit gets its triangles one by one from the start, also where the hit test reads no picture (rt.c rtReadsPicture)
  SHADER_FORM_RT_ONLY_HIT = 1u << 1,       // with SHADER_OPT_RT_NATIVE: a ray loop that kOnlyHit (rt.c) knows as one any-hit question becomes that one question
  SHADER_FORM_RT_STATED = 1u << 5,         // with SHADER_OPT_RT_NATIVE: buffers whose format and shape are stated for the shader (gpuc/compile/stated.h) are read and written directly. Right only while the shader's line in form_facts.tsv holds:
                                           // for a copy that is checked before each dispatch, never for a shader's only form. XNATIVE_STATED=1 asks for it
  SHADER_FORM_CUT = 1u << 2,               // converter route: large plain parts of the finished library's main function become functions of their own (gpuc/compile/cut.h). XNATIVE_CUT=1 asks for it for every compute program
  SHADER_FORM_ONCE = 1u << 3,              // converter route: a buffer descriptor out of memory is worked out once for all reads through it (LEAN_ONCE, gpuc/backend/dxil_once.h)
  SHADER_FORM_OWN = 1u << 4,               // converter route, waves of 32: a question to the wave that is proven to be the lane's own is answered by the lane (LEAN_OWN, dxOwnAsks in gpuc/backend/dxil_alone.h). Our own Metal text with bound slots: the same proof, waves of 64 too (e2PlanOwn, gpuc/v2/emit2.c)
  SHADER_FORM_CONST = 1u << 6,             // converter route: the game's constant buffers are read from Metal's constant memory in the finished library (gpuc/compile/constmem.h), not where the shader empties the console's scalar cache
  SHADER_FORM_JOIN = 1u << 7,              // a stretch of code that stands twice, for two sets of lanes, runs once for both (gpuc/compile/join.h)
  SHADER_FORM_TEXT = 1u << 8,              // Metal text: branches with a shared end as nested ifs (e2EmitNested, gpuc/v2/emit2.c), and stores of one channel through a descriptor in memory written directly (rtPutDirect, gpuc/compile/rt.c)
  SHADER_FORM_SLOTS = 1u << 9,             // our own Metal text with bound slots, fewer than 96 of them: the table of addresses is read from Metal's constant memory (gpucSlotsConstText, gpuc/compile/compile.c)
  SHADER_FORM_FIRST = 1u << 10,            // our own Metal text: questions for the first lane that is on, where lane 0 is known to be it or only that lane reads the answer (gpuc2FirstLane, gpuc/v2/first2.c)
  SHADER_FORM_VIEW = 1u << 11,             // our own Metal text: a picture read several times by one row of the view table has its handle fetched once, where the row is made (e2PlanViewOnce, gpuc/v2/emit2.c)
  SHADER_FORM_RT_ALL = 1u << 12,           // with SHADER_OPT_RT_NATIVE: every triangle comes from the query from the start, not the nearest first: for a program whose result depends on triangles it refused (a count, a kept distance).
                                           // Turns the choices of SHADER_OPT_RT_BRANCH off: they were never compared in this form
  SHADER_FORM_RCP = 1u << 13,              // converter route: v_rcp_f32 rounded correctly, not Apple's quick 1/x (off by a last place or two): for a program whose yes/no test sits on such a value, x/w at the edge of a
                                           // texel or a fade that must reach exactly 0 (dxil_emit.c)
  // 14, 15 and 17 are taken by branches that wait
  SHADER_FORM_ROAD = 1u << 18,             // converter route: the menu's row "Smooth road near cars" in the one program it is for (gpuc/v2/road2.c); any other is refused. Not the exact picture
};

// The same field for a mesh program.
enum { SHADER_MESH_FORM_WIRE = 1u << 0 };   // the overhead wires for the pass after the upscaler (wire2.c, xn_wires_after.inc)
// The same field for a pixel program, above the bits of its eight colour targets. Asked for by xn_short_pixels.h only.
enum {
  SHADER_PIXEL_FORM_HAND = 1u << 16,       // short pixel form: every input that the program interpolates itself is worked out by its own two steps, as in our Metal text (build2.c, b2PairsLate)
  SHADER_PIXEL_FORMS = 0xffff0000u,
};

typedef struct {
  uint32_t flags;               // SHADER_OPT_*
  uint32_t simd_width;          // 0 = compiler default (32)
  uint32_t static_sampler_base; // First row in GpuEnv.samplers for static samplers (0 => nsamplers - 1 - k)
  uint32_t target_uint_mask;    // Bitmask of color attachments with unsigned integer pixel formats (pixel stage); compute stage: SHADER_FORM_* (such a program has no targets, and its option bits have run out)
  uint32_t target_sint_mask;    // Bitmask of color attachments with signed integer pixel formats (pixel stage)
  uint32_t extra_attr_mask;     // Bitmask of extra user(aK) semantics for VS/MS to zero-emit if unwritten
  uint32_t extra_attr_l_mask;   // Bitmask of extra user(lK) semantics for VS/MS to zero-emit if unwritten
  uint32_t extra_attr_h_mask;   // Bitmask of extra user(hK) semantics for VS/MS to zero-emit if unwritten
  uint64_t attr_width_a;        // Compact mode: 2 bits/semantic (0=skip, 1=float2, 2=float3, 3=float4)
  uint32_t has_vfetch_map;      // Nonzero if vertex fetch map below is populated from InputLayout
  uint8_t  vfetch_slot[32];     // ISG1 row -> vb_table index (0xff = unbound)
  uint8_t  vfetch_instanced[32];// ISG1 row -> 0 per-vertex, 1 per-instance
  uint32_t vfetch_step[32];     // ISG1 row -> InstanceDataStepRate
  uint32_t ps_rt_chan_mask;     // Rank 3: 4 bits/RT live RGBA channel mask (valid when SHADER_OPT_PS_RT_MASK set)
} ShaderCompileOpts;

typedef struct {
  ShaderStage stage;
  uint32_t simd_width;
  uint32_t group[3];
  uint32_t guest_group[3];        // Original guest threadgroup dimensions (before dual Wave64 Metal packing)
  uint32_t user_words;
  uint32_t lds_bytes;
  uint32_t scratch_bytes_per_lane;
  uint32_t targets_written;       // Bitmask of color targets written (pixel)
  uint32_t targets_uint_mask;     // Bitmask of integer color targets (pixel)
  uint32_t attr_read_a;           // Bitmask of user(aK) semantics read by pixel stage
  uint32_t attr_read_l;           // Bitmask of user(lK) semantics read by pixel stage
  uint32_t attr_read_h;           // Bitmask of user(hK) semantics read by pixel stage
  uint64_t attr_width_a;          // 2 bits/semantic: 0=unused, 1=float2, 2=float3, 3=float4
  uint32_t mesh_vertices;
  uint32_t mesh_primitives;
  uint32_t wave64_cross_half;     // Nonzero if shader uses cross-half wave64 ops
  uint32_t stores_memory;
  uint32_t stores_image;
  uint32_t writes_depth;
  uint32_t kills;
  uint32_t static_sampler_count;
  uint32_t static_samplers[8][4]; // Native RDNA2 SQ_IMG_SAMP_WORD0..3 for SmpStatic(k)
  // Rank 1 Phase 1: symbolic resource binding plan digest & summary.
  uint8_t  bind_plan_digest[32];
  uint32_t bind_plan_flags;
  uint16_t bind_nslots;
  uint16_t bind_n_static_cb, bind_n_static_view, bind_n_static_samp, bind_n_static_buf;
  uint16_t bind_n_dynamic, bind_n_escaped;
  uint16_t cs_no_1d; // Proven free of 1D/1D-array image ops. Zero includes unknown.
  uint32_t atomic64; // R86-20b-1: legacy MSL uses 64-bit (ulong) texture atomics (Apple9 + RG32Uint/Sint ShaderAtomic)
  uint32_t img_wr_static; // R86-24b (L2): every image store / atomic is through a static slotted view (gpuReflect)
  uint32_t rb_slot_mark;  // R86-24b (L5): legacy MSL of this build marks the ticket's RB-1b slot row (gpuReflect)
} ShaderReflect;

typedef struct {
  uint8_t *ir_bytes;    // LLVM/Metal AIR IR text or bitcode (owned; free via shaderFree)
  size_t ir_len;
  ShaderReflect reflect;
  char entry[64];
  char why[160];        // Exact refusal reason when return != SHADER_OK
  void *bind_slots;     // Optional owned ExecBindSlot[nbind_slots] (Rank 1 native binding; free via shaderFree)
  uint32_t nbind_slots;
  uint64_t bind_plan_hash;
  void *msc_abi;        // Optional owned DxilAbi (Rank 2B DXIL->MSC compute; free via shaderFree)
  uint32_t msc_abi_bytes;
} ShaderOutput;

// 1 when a compute program holds a buffer_load_format_* or buffer_store_format_*, whose format stands in the buffer's descriptor. Only such a program can come out otherwise with
// SHADER_OPT_FORMAT_TABLE.
int shaderReadsFormats(const uint8_t *guest_bytes, size_t guest_len);
int shaderReadsCorners(const uint8_t *guest_bytes, size_t guest_len);   // mesh: ds_swizzle
int gpuc2Corners(void);   // XNATIVE_CORNERS (alone2.c)

// Compile a guest console shader container (.guest / DXBC-wrapped native RDNA2) to Metal AIR IR.
ShaderErr shaderCompile(const uint8_t *guest_bytes, size_t guest_len,
                        const ShaderCompileOpts *opts, ShaderOutput *out);
// Rank 1 Phase 4: compile with optional VariantProof specialization (NULL = general bound when SHADER_OPT_NATIVE_BIND is set).
ShaderErr shaderCompileBound(const uint8_t *guest_bytes, size_t guest_len,
                             const ShaderCompileOpts *opts, const void *variant_proof,
                             ShaderOutput *out);
void shaderFree(ShaderOutput *out);

// ABI layout parity verification called by `./xn build` and `./xn gate`.
int shaderVerifyAbiLayout(void);

// Parse shader codegen env strings into canonical SHADER_OPT_* bits (always sets SHADER_OPT_ENV_RESOLVED).
// Single source of truth shared by stage-cache keying and code generation.
uint32_t shaderParseEnvFlags(const char *tg64_env, const char *force_dual_env,
                             const char *tripwires_env, const char *hw_rt_env);
// Read process shader env vars once and return canonical SHADER_OPT_* bits.
uint32_t shaderEnvFlags(void);
// Resolve SHADER_OPT_ENV_MASK consistently: preserve caller bits when SHADER_OPT_ENV_RESOLVED is set,
// otherwise replace SHADER_OPT_ENV_MASK with shaderEnvFlags().
uint32_t shaderResolveFlags(uint32_t flags);
// R86-61: gpuc optimization toggles; env "0" turns one OFF, "1" turns it ON, unset = production default:
//   XNATIVE_GPUC_EXEC_DEMAND (opt2 lane-demand BDD growth budget 16 -> 2048 nodes), XNATIVE_GPUC_CB_RAW_REUSE (opt2
//   component-level CB_LOAD reuse, MSC non-pixel >= 16K words), XNATIVE_GPUC_LATE_IP (emit2 late interpolation planes).
//   The R86-61 returning-atomic operand-demand fix in opt2 is a soundness fix and is not toggled.
// Production defaults: CB_RAW_REUSE and LATE_IP on, EXEC_DEMAND OFF (R86-61 offline eval: net-neutral G17S stack with
// ~1 in 8 touched stages worse, it rewrites the stock of 29 / 289 gold105_r86_60a_pack rows and changed one stage's
// bind-plan hash, losing its slot-class facts). shaderGpucR61OffMask: bit set = option off.
// shaderGpucR61KeyMask: deviation from the production defaults; gfx_pso.c hashes a non-zero value into every
// stage-cache key, so an ablation never reads or writes a production stage.
enum { SHADER_GPUC_R61_EXEC_DEMAND = 1u, SHADER_GPUC_R61_CB_RAW_REUSE = 2u, SHADER_GPUC_R61_LATE_IP = 4u };
#define SHADER_GPUC_R61_DEFAULT_OFF SHADER_GPUC_R61_EXEC_DEMAND
uint32_t shaderGpucR61OffMask(void);
uint32_t shaderGpucR61KeyMask(void);
// R86-69: gpuc optimization toggles (all default ON; env "0" disables):
//   XNATIVE_GPUC_MIN_BUF_SIZE   (static CB/BUF min_bytes bounds-check elision in .st.classes)
//   XNATIVE_GPUC_MUL_LEGACY_EXT (UNORM/SNORM texture finiteness + wider optZeroSignUse)
//   XNATIVE_GPUC_ATOM_U32_ONLY  (DX_ATOM_U32_ONLY guarded-atomic-only null UAV)
//   XNATIVE_GPUC_NATIVE_F16     (R86-69B: native DX_TY_HALF binary16 ALU + fpext/fptrunc + 16-bit pack folding)
//   XNATIVE_GPUC_DXIL_FMF       (R86-69B: LLVM 3.7 FMF 0x19 UnsafeAlgebra|NoSignedZeros|AllowReciprocal + float CSE/folding)
enum {
  SHADER_GPUC_R69_MIN_BUF_SIZE   = 1u << 0,
  SHADER_GPUC_R69_MUL_LEGACY_EXT = 1u << 1,
  SHADER_GPUC_R69_ATOM_U32_ONLY  = 1u << 2,
  SHADER_GPUC_R69_NATIVE_F16     = 1u << 3,
  SHADER_GPUC_R69_DXIL_FMF       = 1u << 4,
};
uint32_t shaderGpucR69OffMask(void);
// Resolved Metal toolchain version string (cached once per process; "" if probe failed -> bypass disk caches).
const char *shaderToolchainVersion(void);
// SHA-256 hex digest of all gpuc compiler sources & embedded Metal helper texts (XN_GPUC_BUILD_ID).
const char *shaderGpucBuildId(void);
// Non-empty GPUC_LOOK override directory if set in process env, else NULL.
const char *shaderGpucLookDir(void);
// MC2-RAWPAGES: 1 when XNATIVE_RAWPAGES=1, 2 when =w (writes only) (read once by src/app/xn_config.c, which defines it strongly; the weak
// default in metal.c returns 0, so binaries without xn_config never build the variant).
int xnRawpagesFlag(void);
// MC2-RT-GPU: 1 when XNATIVE_READTHROUGH=1 (xn_config.c strong; weak default 0 in metal.c).
int xnReadthroughFlag(void);

enum {
  XN_SHADER_FP_VERSION = 1,
  XN_SHADER_FP_BUILD_ID_MAX = 96,
  XN_SHADER_FP_TOOLCHAIN_MAX = 256,
  XN_SHADER_FP_READTHROUGH = 0x10,   // in XnShaderFingerprint.rawpages: the MC2-RT-GPU read-through variant
  XN_SHADER_FP_RT_COUNT = 0x20,      //   ... its counting measurement form
  XN_SHADER_FP_RT_INLINE = 0x40,     //   ... its always_inline form
  XN_SHADER_FP_RT_DESC = 0x80        //   ... its descriptor-level (v-c) form; RT_COUNT | RT_DESC: its POISON-COMPARE form
};

// Unified shader codegen fingerprint (TA §2.8 item 4).
// Lists every input that changes generated MSL / Metal AIR code and is hashed by both
// the stage-cache key (src/gfx/gfx_pso.c) and the metallib key (src/gpuc/compile/metal.c).
// The number of the native ray text (rt.c) in every key. Raise it whenever that text changes, here and nowhere else: compile.c and the cache key both read it. (29 Dec 2026: raised in compile.c
// alone, the cache went on handing out the text of number 8 in every game.)
#define XN_RT_NATIVE_TEXT 31u
typedef struct {
  char    gpuc_build_id[XN_SHADER_FP_BUILD_ID_MAX];      // XN_GPUC_BUILD_ID (64-hex SHA-256)
  char    toolchain_version[XN_SHADER_FP_TOOLCHAIN_MAX]; // Normalized `metal --version` banner (no InstalledDir)
  uint8_t tripwire_mode;  // 0 = off, 1 = XNATIVE_GPU_TRIPWIRES>0 (SHADER_OPT_GPU_TRIPWIRES)
  uint8_t tg64_mode;      // 0 = auto (unset), 1 = off (=0, SHADER_OPT_TG64_OFF), 2 = forced on (>0, SHADER_OPT_TG64_ON)
  uint8_t force_dual;     // 0 = off, 1 = XNATIVE_FORCE_DUAL non-empty non-"0" (SHADER_OPT_FORCE_DUAL)
  uint8_t fast_math;      // 0 = strict/exact, 1 = relaxed fast-math (SHADER_OPT_FAST_MATH)
  uint8_t fault_trap;     // 0 = off, 1 = record bad/stale descriptor tags (SHADER_OPT_FAULT_TRAP)
  uint8_t rt_compile;     // 1 = HW RT loop lowering enabled (default), 0 = disabled (SHADER_OPT_NO_HW_RT), XN_RT_NATIVE_TEXT = SHADER_OPT_RT_NATIVE
  uint8_t rawpages;       // MC2-RAWPAGES: 1 R+W marks, 2 W marks only (low 4 bits); MC2-RT-GPU: XN_SHADER_FP_READTHROUGH;
                          // each hashed only when non-zero, so off keys are unchanged
  uint8_t reserved[1];    // Explicit padding; ignored when hashing
} XnShaderFingerprint;

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L && !defined(__cplusplus)
_Static_assert(sizeof(XnShaderFingerprint) == 360, "XnShaderFingerprint layout mismatch");
#endif

static inline size_t xnShaderBoundedLen(const char *s, size_t max_len) {
  if (!s) return 0;
  size_t n = 0;
  while (n < max_len && s[n] != '\0') n++;
  return n;
}

static inline void xnShaderZeroBytes(void *dst, size_t n) {
  unsigned char *p = (unsigned char *)dst;
  for (size_t i = 0; i < n; i++) p[i] = 0;
}

static inline void xnShaderCopyBounded(char *dst, size_t cap, const char *src) {
  if (!dst || cap == 0) return;
  size_t i = 0;
  if (src) {
    while (i + 1 < cap && src[i] != '\0') {
      dst[i] = src[i];
      i++;
    }
  }
  while (i < cap) dst[i++] = '\0';
}

// Populate XnShaderFingerprint from already-resolved SHADER_OPT_* flags.
// Canonical mode mapping matches shaderBuildGpuOptions() and resolveGpuOptions().
static inline void xnShaderFingerprintFill(XnShaderFingerprint *out,
                                           const char *gpuc_build_id,
                                           const char *toolchain_ver,
                                           uint32_t resolved_flags) {
  if (!out) return;
  xnShaderZeroBytes(out, sizeof *out);
  xnShaderCopyBounded(out->gpuc_build_id, sizeof out->gpuc_build_id, gpuc_build_id);
  xnShaderCopyBounded(out->toolchain_version, sizeof out->toolchain_version, toolchain_ver);
  out->tripwire_mode = (resolved_flags & SHADER_OPT_GPU_TRIPWIRES) ? 1u : 0u;
  out->tg64_mode = (resolved_flags & SHADER_OPT_TG64_ON) ? 2u :
                   (resolved_flags & SHADER_OPT_TG64_OFF) ? 1u : 0u;
  out->force_dual = (resolved_flags & SHADER_OPT_FORCE_DUAL) ? 1u : 0u;
  out->fast_math = (resolved_flags & SHADER_OPT_FAST_MATH) ? 1u : 0u;
  out->fault_trap = (resolved_flags & SHADER_OPT_FAULT_TRAP) ? 1u : 0u;
  out->rt_compile = (resolved_flags & SHADER_OPT_RT_NATIVE) ? XN_RT_NATIVE_TEXT | ((resolved_flags & SHADER_OPT_RT_BRANCH) ? 0x80u : 0u) : (resolved_flags & SHADER_OPT_NO_HW_RT) ? 0u : 1u;
  out->rawpages = (resolved_flags & SHADER_OPT_RAWPAGES) ? ((resolved_flags & SHADER_OPT_RAWPAGES_W) ? 2u : 1u) : 0u;
  if (resolved_flags & SHADER_OPT_READTHROUGH) out->rawpages |= XN_SHADER_FP_READTHROUGH;
  if ((resolved_flags & SHADER_OPT_READTHROUGH) && (resolved_flags & SHADER_OPT_READTHROUGH_COUNT)) out->rawpages |= XN_SHADER_FP_RT_COUNT;
  if ((resolved_flags & SHADER_OPT_READTHROUGH) && (resolved_flags & SHADER_OPT_READTHROUGH_INLINE)) out->rawpages |= XN_SHADER_FP_RT_INLINE;
  if ((resolved_flags & SHADER_OPT_READTHROUGH) && (resolved_flags & SHADER_OPT_READTHROUGH_DESC)) out->rawpages |= XN_SHADER_FP_RT_DESC;
  if ((resolved_flags & SHADER_OPT_READTHROUGH) && (resolved_flags & SHADER_OPT_READTHROUGH_POISON))  // the count and desc forms
    out->rawpages |= XN_SHADER_FP_RT_COUNT | XN_SHADER_FP_RT_DESC;                                  // never combine: poison
}

// Canonical length-prefixed byte stream feeder for XnShaderFingerprint.
// Shared verbatim by both stage-cache keying (gfx_pso.c) and metallib keying (metal.c).
// Uses bounded scans so non-NUL-terminated buffers cannot overread, and ignores reserved[].
static inline void xnShaderFingerprintFeed(const XnShaderFingerprint *fp,
                                           void (*update)(void *ctx, const void *buf, size_t len),
                                           void *ctx) {
  if (!fp || !update) return;
  static const char tag[16] = "XN_SHADER_FP_V1";
  update(ctx, tag, sizeof tag);
  uint32_t ver = (uint32_t)XN_SHADER_FP_VERSION;
  uint8_t ver_le[4] = {
    (uint8_t)(ver & 0xffu),
    (uint8_t)((ver >> 8) & 0xffu),
    (uint8_t)((ver >> 16) & 0xffu),
    (uint8_t)((ver >> 24) & 0xffu),
  };
  update(ctx, ver_le, sizeof ver_le);
  uint32_t id_len = (uint32_t)xnShaderBoundedLen(fp->gpuc_build_id, sizeof fp->gpuc_build_id);
  uint8_t id_le[4] = {
    (uint8_t)(id_len & 0xffu),
    (uint8_t)((id_len >> 8) & 0xffu),
    (uint8_t)((id_len >> 16) & 0xffu),
    (uint8_t)((id_len >> 24) & 0xffu),
  };
  update(ctx, id_le, sizeof id_le);
  if (id_len) update(ctx, fp->gpuc_build_id, id_len);
  uint32_t tc_len = (uint32_t)xnShaderBoundedLen(fp->toolchain_version, sizeof fp->toolchain_version);
  uint8_t tc_le[4] = {
    (uint8_t)(tc_len & 0xffu),
    (uint8_t)((tc_len >> 8) & 0xffu),
    (uint8_t)((tc_len >> 16) & 0xffu),
    (uint8_t)((tc_len >> 24) & 0xffu),
  };
  update(ctx, tc_le, sizeof tc_le);
  if (tc_len) update(ctx, fp->toolchain_version, tc_len);
  uint8_t modes[6] = {
    fp->tripwire_mode,
    fp->tg64_mode,
    fp->force_dual,
    fp->fast_math,
    fp->fault_trap,
    fp->rt_compile,
  };
  update(ctx, modes, sizeof modes);
  const uint8_t rp_mode = (uint8_t)(fp->rawpages & 0x0fu);
  if (rp_mode) {  // MC2-RAWPAGES: appended only for the variant, so every flag-off key stays byte-identical
    static const char rp_tag[16] = "XN_RAWPAGES_V2";  // V2: MC2-CUTOVER WP3 (slot UAV rows; WMARK-BYTE block masks)
    update(ctx, rp_tag, sizeof rp_tag);
    update(ctx, &rp_mode, 1);
  }
  if (fp->rawpages & XN_SHADER_FP_READTHROUGH) {  // MC2-RT-GPU: likewise only for the read-through variant
    static const char rt_tag[18] = "XN_READTHROUGH_V1";
    const uint8_t on = (uint8_t)(1u | (fp->rawpages & (XN_SHADER_FP_RT_COUNT | XN_SHADER_FP_RT_INLINE | XN_SHADER_FP_RT_DESC)));  // 1: the shipped variant (keys unchanged)
    update(ctx, rt_tag, sizeof rt_tag);
    update(ctx, &on, 1);
  }
}

// Build XnShaderFingerprint from SHADER_OPT_* flags (resolving env flags if needed).
// Passing NULL for gpuc_build_id or toolchain_ver substitutes shaderGpucBuildId() / shaderToolchainVersion().
void shaderFingerprintFromFlags(uint32_t shader_opt_flags,
                                const char *gpuc_build_id,
                                const char *toolchain_ver,
                                XnShaderFingerprint *out);
// SHA-256 digest (32 raw bytes or 64 lowercase hex chars + NUL) of XnShaderFingerprint.
void shaderFingerprintDigest(const XnShaderFingerprint *fp, uint8_t out_sha256[32]);
void shaderFingerprintHex(const XnShaderFingerprint *fp, char out_hex[65]);
// Content-addressed metallib cache key hashing XnShaderFingerprint + compile flags + MSL text.
void shaderMetallibKey(const XnShaderFingerprint *fp,
                       const char *msl_text, size_t msl_len,
                       int preserve_inv,
                       uint8_t out_sha256[32]);
// Compile MSL text to a Metal .metallib on CPU (no Metal device) keyed on XnShaderFingerprint.
int shaderCompileMetalWithFingerprint(const char *msl_text, size_t msl_len,
                                      const XnShaderFingerprint *fp, int preserve_inv,
                                      uint8_t **out_lib, size_t *out_bytes, char why[160]);

#ifdef __cplusplus
}
#endif
#endif
