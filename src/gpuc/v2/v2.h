// gpuc2: Clean C23 typed-SSA middle-end + BDD EXEC/mask algebra + SSA resource provenance
// + structured control flow + typed Metal 4 MSL emitter.
// Shares gpuc's decoder (decode.c), container loader (open.c), program/CFG builder (program.c/flow.c),
// ISA pure-leaf tables (vector.inc / scalar table), and runtime helpers (prelude/memory/images/formats.metal).
#ifndef XNATIVE_GPUC_V2_H
#define XNATIVE_GPUC_V2_H

#include "../compile/gpuc.h"
#include "access2.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Return codes for gpuc2Translate
enum {
  GPU2_OK        = 0,  // Translated cleanly by gpuc2
  GPU2_FALLBACK  = 1,  // Feature/opcode not yet handled by gpuc2 -> caller falls back to gpuc1
  GPU2_NEED_DUAL = 2,  // Wave64 single/tg64 requires next mode (tg64 or dual) in compile.c
  GPU2_REFUSED   = -1, // Hard ISA/contract refusal
};

// Typed SSA value types
typedef enum {
  V2_T_VOID = 0,
  V2_T_U32,
  V2_T_I32,
  V2_T_F32,
  V2_T_U16,
  V2_T_I16,
  V2_T_F16,
  V2_T_U64,
  V2_T_BOOL,
  V2_T_U32x2,
  V2_T_U32x3,
  V2_T_U32x4,
  V2_T_CB,       // Compact 12-byte constant buffer handle {constant uint *ptr; uint lim;}
  V2_T_WINBASE,  // Hoisted uniform WinBase handle {ulong base, host; uint limit, wlimit;}
  V2_T_RAWBUF,   // Hoisted uniform buffer descriptor V2BD {uint4 d; ulong host; uint stride, fast_cnt, fast_olim;}
  V2_T_VIEW,     // Validated ViewRow index (uint row, optional vcls; NEVER raw MTLResourceID!)
  V2_T_SAMPLER,  // Validated SamplerRow index or constexpr sampler id
} V2Type;

typedef uint32_t V2Val;
#define V2_VAL_NONE 0xffffffffu

// Uniformity lattice (matches Apple Silicon SIMD32 / guest Wave64)
enum {
  V2_UNI_DIV    = 0, // May vary across lanes in a Metal SIMD32
  V2_UNI_SIMD32 = 1, // Uniform across a Metal SIMD32
  V2_UNI_WAVE   = 2, // Uniform across entire guest wave (all 64 lanes in Wave64, or 32 in Wave32)
  V2_UNI_CONST  = 3, // Compile-time constant
};

// Instruction flags
enum {
  V2_F_SIDE_FX     = 1u << 0, // Cannot be DCE'd (stores, atomics, exports, kills, barriers, fences)
  V2_F_COHERENT    = 1u << 1, // GLC / SLC / coherent(device)
  V2_F_CONST_SPACE = 1u << 2, // Safe to load via constant address space (addrspace(2))
  V2_F_HAS_EXEC    = 1u << 3, // Last operand in arg_pool is explicit V2_T_BOOL exec predicate
  V2_F_WQM         = 1u << 4, // Pixel shader whole-quad-mode active
  V2_F_CLAMP       = 1u << 5, // Saturate [0,1] output modifier
  V2_F_OMOD_MASK   = 3u << 6, // Output modifier: 0=none, 1=*2, 2=*4, 3=*0.5
  V2_F_OMOD_SHIFT  = 6u,
  V2_F_DEAD        = 1u << 8, // Marked dead by DCE
  V2_F_UNIFORM_OP  = 1u << 9, // Computed uniformly across wave/SIMD32
  V2_F_RAW_DESC    = 1u << 10,// Descriptor came from proven uniform descriptor table
  V2_F_PURE_ALU    = 1u << 11,// Pure lane-local ALU (safe to speculate / drop psel if inactive unread)
};

// Orthogonal SSA opcodes
typedef enum {
  V2_OP_NOP = 0,
  // SSA core
  V2_OP_PARAM,        // Entry live-in guest register/sysval: aux0=reg (0..128 scalar, 256..511 vgpr)
  V2_OP_CONST,        // Compile-time constant: imm64 holds value (u32/u64/bool)
  V2_OP_PHI,          // Block-top SSA join: args[0..npred-1] aligned with phi_blks[0..npred-1]
  V2_OP_PSEL,         // Predicated lane write: args[0]=cond(bool), args[1]=new_val, args[2]=old_val
  V2_OP_SELECT,       // Value select (v_cndmask / s_cselect): args[0]=cond, args[1]=true_val, args[2]=false_val
  V2_OP_COPY,         // Identity copy (eliminated by copy-prop)
  V2_OP_BITCAST,      // Bitwise reinterpret (u32 <-> f32 <-> i32)
  V2_OP_PACK2,        // Pack 2 u32 -> u64 (args[0]=lo, args[1]=hi)
  V2_OP_EXTRACT_LO,   // Low 32 bits of u64
  V2_OP_EXTRACT_HI,   // High 32 bits of u64
  V2_OP_RESULT_PART,  // Extract word aux0 (1..15) from multi-word load/op args[0]
  // Boolean / Mask algebra (for EXEC, VCC, SCC, WQM)
  V2_OP_BOOL_NOT,     // !a
  V2_OP_BOOL_AND,     // a && b
  V2_OP_BOOL_OR,      // a || b
  V2_OP_BOOL_XOR,     // a != b
  V2_OP_BOOL_ANDN2,   // a && !b
  V2_OP_BOOL_ORN2,    // a || !b
  V2_OP_BOOL_NAND,    // !(a && b)
  V2_OP_BOOL_NOR,     // !(a || b)
  V2_OP_BOOL_XNOR,    // a == b
  V2_OP_WQM,          // Quad-any expansion of bool mask (s_wqm)
  V2_OP_NONHELPER,    // !simd_is_helper_thread() (pixel dual-predicate WQM)
  // Pure Scalar & Vector ALU (backed by shared ISA row tables!)
  V2_OP_SALU,         // aux0=scalar row index or special subop, aux1=subflags
  V2_OP_VALU,         // aux0=vector.inc row index or special subop, aux1=mod_bits (neg/abs/opsel/sdwa)
  V2_OP_MUL_LEGACY,   // First-class v_mul_legacy_f32 (args[0]=a, args[1]=b) for exact Phase-5 discharge
  V2_OP_MAD_LEGACY,   // First-class v_mad_legacy_f32 / v_mac_legacy_f32 (args[0]=a, args[1]=b, args[2]=c)
  V2_OP_CMP,          // Scalar or vector compare -> V2_T_BOOL (aux0=V2CmpOp, aux1=type/mods)
  V2_OP_CARRY_ADD,    // v_add_co / v_add_co_ci: produces u32 result; V2_OP_CARRY_OUT produces bool carry
  V2_OP_CARRY_SUB,    // v_sub_co / v_sub_co_ci / v_subrev_co
  V2_OP_CARRY_OUT,    // Bool carry/borrow companion of CARRY_ADD/SUB
  // Cross-lane / Wave ops
  V2_OP_ANY,          // simd_any(mask) / wave-any(mask) -> uniform bool
  V2_OP_BALLOT,       // simd_ballot(mask) -> uniform u32/u64
  V2_OP_MASK_BIT,     // Extract this lane's bit from a scalar mask value: (u >> lane) & 1
  V2_OP_READFIRSTLANE,// args[0]=val, args[1]=exec -> uniform u32
  V2_OP_READLANE,     // args[0]=val, args[1]=lane -> uniform u32
  V2_OP_WRITELANE,    // args[0]=val, args[1]=lane, args[2]=old -> u32
  V2_OP_MBCNT,        // aux0=0(lo)/1(hi), args[0]=mask, args[1]=addend
  V2_OP_PERMLANE,     // aux0=op, args...
  V2_OP_DPP,          // DPP8 / DPP16 lane shuffle (returns src0 u32)
  V2_OP_DPP_VALID,    // DPP8 / DPP16 per-lane write-enable mask (returns bool)
  V2_OP_PIXEL_REDUCE, // Reduce pixel or compute values within a SIMD group or across both halves of a wave.
  // Resource provenance & memory
  V2_OP_USER_PTR,     // Uniform host pointer translated from user[aux0] (32-bit desc ptr or 64-bit)
  V2_OP_RODATA_ADDR,  // s_getpc_b64 + const offset -> tagged code_[] address (aux0=word_off)
  V2_OP_SMEM_LOAD,    // Scalar load: aux0=ndwords(1,2,4,8,16), aux1=const_off, args[0..]=base(,off)(,exec)
  V2_OP_LOAD_WB,      // Hoisted uniform WinBase from 64-bit base pair: args[0]=lo, args[1]=hi -> V2_T_WINBASE
  V2_OP_WB_LOAD,      // Hoisted WinBase scalar load: args[0]=wb, args[1]=so, aux0=ndwords, aux1=zero_so, imm64=off
  V2_OP_LOAD_CB,      // Construct compact 12-byte CB from 4 descriptor u32s: args[0..3]=d0..d3
  V2_OP_CB_LOAD,      // Uniform constant-cache load from CB: args[0]=cb, args[1]=byte_off, aux0=ndwords
  V2_OP_LOAD_BD,      // Hoisted uniform V2BD from 4 descriptor u32s: args[0..3]=d0..d3 -> V2_T_RAWBUF
  V2_OP_BD_LOAD,      // Hoisted V2BD load: args[0]=bd, args[1]=vidx, args[2]=voff, args[3]=soff, args[4]=exec
  V2_OP_BD_STORE,     // Hoisted V2BD store: args[0]=bd, args[1]=vidx, args[2]=voff, args[3]=soff, args[4..4+cnt-1]=vals, args[4+cnt]=exec
  V2_OP_BUF_LOAD,     // MUBUF/MTBUF load (aux0=ndwords/format/flags, args=d0..d3, vidx, voff, soff, exec)
  V2_OP_BUF_STORE,    // MUBUF/MTBUF store
  V2_OP_BUF_ATOMIC,   // MUBUF atomic
  V2_OP_GLOBAL_LOAD,  // GLOBAL/FLAT load
  V2_OP_GLOBAL_STORE, // GLOBAL/FLAT store
  V2_OP_GLOBAL_ATOMIC,// GLOBAL/FLAT atomic
  V2_OP_RESOLVE_VIEW, // Validate 8-word T# -> V2_T_VIEW (uint row): args[0..7]=a0..b3, aux0=need_cls
  V2_OP_RESOLVE_SAMP, // Validate 4-word S# -> V2_T_SAMPLER: args[0..3]=s0..s3, aux0=is_cmp
  V2_OP_IMG_OP,       // Image sample/load/store/gather/atomic/getinfo (aux0=C.op index)
  V2_OP_BVH_INTERSECT,// Hardware-emulated BVH4 ray-box/tri intersection (aux0=is64|(dmask<<8))
  V2_OP_LDS_OP,       // DS load/store/atomic/swizzle (aux0=C.op index)
  // Stage & synchronization
  V2_OP_INTERP,       // Pixel attribute interpolation: aux0=attr, aux1=(chan|mode<<2|half<<6|f16<<8)
  V2_OP_VFETCH,       // Vertex fetch shader (s_swappc_b64): args[0..2]=lo,hi,exec; RESULT_PARTs unpack channels
  V2_OP_SENDMSG,      // Mesh GS_ALLOC_REQ (s_sendmsg imm=9): args[0]=m0
  V2_OP_EXPORT,       // Pixel/Vertex/Mesh export: aux0=target|(en<<8)|(compr<<12)|(vm<<13), args=v0..v3, exec
  V2_OP_KILL,         // Pixel discard_fragment if !exec: args[0]=exec
  V2_OP_BARRIER,      // s_barrier: aux0=mem_flags mask
  V2_OP_FENCE,        // Device/texture fence: aux0=fence bits
  V2_OP_SET_MODE,     // Dynamic MODE change
  // Block terminators
  V2_OP_JUMP,         // Unconditional jump -> succ[0]
  V2_OP_BRANCH,       // Conditional branch: args[0]=cond(uniform bool), aux0=invert -> succ[0] if true, succ[1] else
  V2_OP_END,          // s_endpgm
  V2_OP_TABLE,        // args[0]=a number below 32; aux0 = row of DxTables.val that holds the answers. Only in the copy of a program that dxTables (backend/dxil_table.h) makes for the DXIL writer
  V2_OP_COUNT
} V2Kind;

// V2_OP_IMG_OP atomic aux1 bits: naddr in [7:0], 0x1000 = glc (returns pre-op value).
// A 64-bit atomic with mask 3 takes the low word, high word and execution mask after the address.
// With glc the IMG_OP result is the old lo dword and V2_OP_RESULT_PART aux0=1 is the old hi dword.
// The bit is only meaningful on image_atomic_* ops: loads / samples pack nregs << 12 into the same aux1 bits, so
// always test it through V2_IMG_IS_ATOM64(op name, aux1).
#define V2_IMG_ATOM64 0x2000u
// The first half precision interpolation step leaves a temporary token that must be resolved before emission.
#define V2_INTERP_P1_TOKEN 0x8000u
#define V2_IMG_IS_ATOM64(nm, aux1) (((aux1) & V2_IMG_ATOM64) != 0u && !strncmp((nm), "image_atomic_", 13))

// Decision diagrams track predicates over lanes.
typedef uint32_t BddId;
#define BDD_FALSE 0u
#define BDD_TRUE  1u
#define BDD_NONE  0xffffffffu

typedef enum {
  BDD_VAR_UNIFORM = 0, // Uniform condition (scc / uniform v_cmp / uniform branch)
  BDD_VAR_LANE    = 1, // Per-lane condition (v_cmp)
  BDD_VAR_PHI     = 2, // Loop/join mask variable
  BDD_VAR_QUAD    = 3, // Quad-reduced (s_wqm)
  BDD_VAR_NONHELP = 4, // !simd_is_helper_thread()
  BDD_VAR_OPAQUE  = 5, // Opaque mask expression (ballot/bit-extract)
} BddVarKind;

typedef struct {
  uint32_t var;  // Variable index (smaller = closer to root)
  BddId    lo;   // Branch when var == 0
  BddId    hi;   // Branch when var == 1
  uint32_t next; // Hash-chain next index
} BddNode;

typedef struct {
  uint8_t  kind;     // BddVarKind
  uint8_t  _pad[3];
  V2Val    val;      // Originating SSA V2Val (for emitter / reverse lookup)
} BddVarInfo;

typedef struct {
  BddNode    *nodes;
  uint32_t    nnodes, cap_nodes;
  uint32_t   *uniq_head; // Hash table for unique (var, lo, hi)
  uint32_t    uniq_mask;
  BddVarInfo *vars;
  uint32_t    nvars, cap_vars;
  // Direct-mapped memo table for binary ops (op, a, b) -> res
  struct { uint32_t op, a, b, res; } *memo;
  uint32_t    memo_mask;
  int         oom;
} BddTab;

void  bddInit(BddTab *t);
void  bddFree(BddTab *t);
BddId bddNewVar(BddTab *t, BddVarKind kind, V2Val val);
BddId bddNot(BddTab *t, BddId a);
BddId bddAnd(BddTab *t, BddId a, BddId b);
BddId bddOr(BddTab *t, BddId a, BddId b);
BddId bddXor(BddTab *t, BddId a, BddId b);
BddId bddAndNot(BddTab *t, BddId a, BddId b); // a & ~b
BddId bddRestrict(BddTab *t, BddId f, uint32_t var, int val);
BddId bddSimplify(BddTab *t, BddId f, BddId ctx); // Minimize f assuming ctx is true
bool  bddImplies(BddTab *t, BddId a, BddId b);    // (a & ~b) == FALSE
bool  bddDisjoint(BddTab *t, BddId a, BddId b);   // (a & b) == FALSE
BddId bddExistsGe(BddTab *t, BddId f, const uint32_t *var_rpo, uint32_t min_rpo);
BddId bddWidenDepth(BddTab *t, BddId f, int max_depth);

// Track where resource descriptors come from.
typedef enum {
  V2_PROV_UNKNOWN = 0,
  V2_PROV_CONST,       // Compile-time constant u64
  V2_PROV_USER_PTR,    // user[slot] translated descriptor-table pointer (constant space!)
  V2_PROV_ADDR_OFF,    // base_prov + const_off (+ optional dyn_val * dyn_scale)
  V2_PROV_RODATA,      // s_getpc_b64 + const_off (program .rodata word offset)
  V2_PROV_CB_DESC,     // 4-word buffer descriptor loaded from a proven table slot
  V2_PROV_VIEW_DESC,   // 8-word image descriptor loaded from a proven table slot
  V2_PROV_SAMP_DESC,   // 4-word sampler descriptor loaded from a proven table slot
} V2ProvKind;

typedef struct {
  uint8_t  kind;       // V2ProvKind
  uint8_t  slot;       // user[] slot or descriptor sub-slot
  uint8_t  is_const;   // 1 if provably read-only (safe for addrspace(2) constant)
  uint8_t  _pad;
  uint32_t base_prov;  // Parent provenance ID (0 = none)
  int64_t  const_off;  // Constant byte offset (or constant value for V2_PROV_CONST)
  V2Val    dyn_val;    // Dynamic offset SSA value (V2_VAL_NONE if pure constant offset)
  uint32_t dyn_scale;  // Byte multiplier of dyn_val (e.g. 16, 32, 64)
} V2Prov;

// Operand modifier pack for V2_OP_VALU / V2_OP_CMP (fits cleanly in aux1 / aux2)
// Per-operand 6-bit slice: bit0=neg, bit1=abs, bit2=sext, bits3..5=sel (0..6, default 6=DWORD)
static inline uint32_t v2PackMod(int neg, int abs_, int sext, int sel) {
  return (uint32_t)((neg ? 1 : 0) | (abs_ ? 2 : 0) | (sext ? 4 : 0) | ((sel & 7) << 3));
}
static inline int v2ModNeg(uint32_t m, int k)  { return (int)((m >> (k * 6)) & 1u); }
static inline int v2ModAbs(uint32_t m, int k)  { return (int)((m >> (k * 6 + 1)) & 1u); }
static inline int v2ModSext(uint32_t m, int k) { return (int)((m >> (k * 6 + 2)) & 1u); }
static inline int v2ModSel(uint32_t m, int k)  { return (int)((m >> (k * 6 + 3)) & 7u); }

// SSA Instruction node
typedef struct {
  uint32_t id;
  uint32_t block;
  uint32_t src_op;   // Original C.op[] index (UINT32_MAX if synthetic)
  uint8_t  kind;     // V2Kind
  uint8_t  type;     // V2Type
  uint8_t  uni;      // V2_UNI_*
  uint8_t  _pad0;
  uint16_t nargs;    // Number of SSA operands in arg_pool[arg_off .. arg_off+nargs)
  uint16_t flags;    // V2_F_*
  uint16_t reg;      // Guest register hint (for PARAM/PHI/debug)
  uint16_t _pad1;
  uint32_t arg_off;  // Offset into V2Func.args[] (and phi_blks[] when V2_OP_PHI)
  V2Val    dst;      // Defined SSA value ID (V2_VAL_NONE if V2_T_VOID)
  uint32_t aux0;     // Op-specific metadata (e.g. table row, attr, target, ndwords)
  uint32_t aux1;     // Op-specific metadata (e.g. operand mods, sdwa dstSel/dstUnused)
  uint64_t imm64;    // Constant value or extra immediate payload
} V2Inst;

// Basic block
typedef struct {
  uint32_t id;
  int32_t  idom;
  int32_t  ipdom;
  int32_t  rpo;
  uint8_t  reachable;
  uint8_t  header;     // Natural loop header
  uint8_t  nsucc;      // 0, 1, or 2
  uint8_t  is_waterfall;
  int32_t  succ[2];
  uint32_t *preds;
  uint32_t  npred, cap_pred;
  uint32_t *phis;
  uint32_t  nphi, cap_phi;
  uint32_t *insts;
  uint32_t  ninst, cap_inst;
  // BDD path & exec summaries computed by opt2
  BddId    path_bdd;   // Path condition known true upon entering this block
  BddId    entry_exec; // EXEC BDD at block entry
} V2Block;

// Accessed .rodata word slice (eliminates multi-megabyte dead code_[] arrays!)
typedef struct {
  uint32_t start_word;
  uint32_t end_word;   // Exclusive
} V2RodataSlice;

// Complete function IR
typedef struct V2Func {
  const C      *c;         // Borrowed gpuc decoded context (program, blocks, ops, options)
  V2Block      *blocks;
  uint32_t      nblock;
  uint32_t     *rpo;
  uint32_t      nrpo;
  int           reducible;

  V2Inst       *insts;
  uint32_t      ninst, cap_inst;
  uint32_t     *def_inst;  // def_inst[val] -> inst id
  BddId        *val_bdd;   // val_bdd[val] -> BDD id (for V2_T_BOOL values, BDD_NONE otherwise)
  BddId        *val_demand; // val_demand[val] -> backward demanded-lane BDD (for val < nval_demand)
  uint32_t      nval_demand;
  uint32_t     *val_prov;  // val_prov[val] -> index into provs[] (0 = unknown)
  uint32_t     *use_cnt;   // use_cnt[val] -> number of live uses
  uint32_t      nval, cap_val;

  V2Val        *args;
  uint32_t     *phi_blks;
  uint32_t      narg, cap_arg;

  BddTab        bdd;
  V2Prov       *provs;
  uint32_t      nprov, cap_prov;

  V2RodataSlice rodata[16];
  uint32_t      nrodata;
  int           rodata_full; // 1 if dynamic/unknown code_[] access requires full table

  // Stage & reflection summary collected by build2/opt2
  int           wave64;
  int           need_dual;
  int           pixel_simd;
  int           uses_quads;
  int           uses_barriers;
  int           lds_atomic;
  int           has_getpc;
  int           uses_memory, uses_formats, uses_views, uses_samplers, uses_lds, uses_bvh;
  int           uses_kills, depth_out, stencil_out, coverage_out;
  uint32_t      exported_mask;
  uint32_t      attr_modes[32];
  uint8_t       attr_chan[32];
  uint8_t       uses_v[256];

  // Diagnostics / telemetry counters
  uint32_t      stat_psel_in, stat_psel_elim;
  uint32_t      stat_wf_found, stat_wf_elim;
  uint32_t      stat_cb_promoted, stat_views_dedup;
  uint32_t      stat_mulleg_in, stat_mulleg_elim;
  uint32_t      stat_phi_arm_elim;  // Count phi operands replaced with zero on unused edges.

  int           msc_route;  // The optimizer uses this flag to recognize the converter path.
  int           halves;     // a mask made of numbers and back was taken for itself (optHalves): only right where v2HalvesApart proves the rest
  int           oom;
  char          fallback_why[160];
} V2Func;

static inline int v2IsTg64Exch(const V2Inst *in) {
  if (in->flags & V2_F_DEAD) return 0;
  if (in->kind == V2_OP_BALLOT && in->type == V2_T_U64) return 1;
  if (in->kind == V2_OP_READFIRSTLANE || in->kind == V2_OP_READLANE) return 1;
  if (in->kind == V2_OP_ANY && in->aux0 == 0u) return 1;
  return 0;
}
static inline int v2Dead(const V2Inst *in) { return (in->flags & V2_F_DEAD) != 0; }
static inline V2Inst *v2Def(const V2Func *fn, V2Val v) { return v < fn->nval && fn->def_inst[v] < fn->ninst ? &fn->insts[fn->def_inst[v]] : NULL; }
static inline V2Inst *v2MatchOp(const V2Func *fn, V2Val v, V2Kind kind, int row) { V2Inst *in = v2Def(fn, v); return in && in->kind == (uint8_t)kind && (row < 0 || in->aux0 == (uint32_t)row) ? in : NULL; }
static inline V2Val v2Arg(const V2Func *fn, const V2Inst *in, uint32_t k) { return in && k < in->nargs ? fn->args[in->arg_off + k] : V2_VAL_NONE; }

// Lifecycle & IR helpers
void     v2FuncInit(V2Func *fn, const C *c);
void     v2FuncFree(V2Func *fn);
int      v2WireForm(V2Func *fn, char why[160]);  // wire2.c: SHADER_MESH_FORM_WIRE; 0: another program, nothing usable
int      v2RoadForm(V2Func *fn, char why[160]);  // road2.c: SHADER_FORM_ROAD; the same
int      v2HalvesApart(V2Func *fn, const char **why);  // halves2.c: every question may be answered by a half's own 32 lanes
uint32_t v2EmitInst(V2Func *fn, uint32_t blk, uint32_t src_op, V2Kind kind, V2Type type,
                    uint16_t flags, uint16_t reg, const V2Val *args, uint8_t nargs);
uint32_t v2EmitPhi(V2Func *fn, uint32_t blk, V2Type type, uint16_t reg,
                   const V2Val *args, const uint32_t *preds, uint32_t npred);
V2Val    v2ConstU32(V2Func *fn, uint32_t blk, uint32_t v);
V2Val    v2ConstU64(V2Func *fn, uint32_t blk, uint64_t v);
V2Val    v2ConstBool(V2Func *fn, uint32_t blk, bool v);
uint32_t v2AddProv(V2Func *fn, V2Prov p);
int      v2AppendArg(V2Func *fn, uint32_t inst_id, V2Val v);
void     v2ComputeUseCounts(V2Func *fn);
int      v2Dominates(const V2Func *fn, uint32_t a, uint32_t b);
// Which `if (ANY(m))` may be `if (m)`: branch_blk[block] = 1, and any_gone[inst] = 1 where nothing else asks that ANY. Both zeroed by the caller.
void     v2PlanPromotions(V2Func *fn, uint8_t *branch_blk, uint8_t *any_gone);
// dxOwnAsks (backend/dxil_alone.h) for the Metal text as well: own[instruction] = 1 for each any() that decides about branches only and that every lane may answer for itself at all of them. Zeroed by the caller; post-dominators needed.
unsigned gpuc2OwnAsks(const V2Func *fn, uint8_t *own);
// first2.c: questions for the first lane whose answer is known before the wave is asked (SHADER_FORM_FIRST). Gives how many places changed.
unsigned gpuc2FirstLane(V2Func *fn);
extern int v2FirstPlant;
void     v2DropUnread(V2Func *fn);   // opt2.c: instructions nobody reads any more
// alone2.c: which questions to the wave a lane may answer for itself. ask[instruction] = 1: this any() or first lane's value must really ask the wave. 0: the program cannot run that way.
typedef struct { unsigned any, any_ask, first, first_ask, quads; const char *no; uint32_t at; } V2Alone;   // quads (mesh): reads of the other corners in a group of four
int      gpuc2Corners(void);   // XNATIVE_CORNERS
extern int v2AlonePlant;   // the unit test's planted faults
int      v2Alone(V2Func *fn, uint8_t *ask, V2Alone *out);
// quads2.c: "is my quad alive" is dropped where no living quad can tell. gone: how many of all; kept: questions to the group that still need it; why: the last one that had to stay
typedef struct { unsigned all, gone, kept; const char *why; } V2Quads;
extern int v2QuadsPlant;   // the unit test's planted faults (5: optNobody, 6: optOwnPlace, opt2.c)
unsigned v2QuadsDead(V2Func *fn, int helpers, V2Quads *out);
// v2RowsOnce (opt2.c): reads of table rows, how many of them went, their checks, repeats no earlier read dominates, refused for the pixels of the earlier read or for who looks, program writes memory.
typedef struct { unsigned reads, gone, checks, apart, lanes, seen, writes; } V2RowsTold;
extern V2RowsTold v2RowsTold;
unsigned v2RowsOnce(V2Func *fn);
extern int v2RowsPlant;
uint32_t v2DomLca(const V2Func *fn, uint32_t a, uint32_t b);
void     v2ComputePostDom(V2Func *fn);

// Each set bit disables an optimization.
uint32_t shaderGpucR61OffMask(void);
uint32_t shaderGpucR61KeyMask(void);   // deviation from the production defaults (stage-cache key input)
#define V2_R61_EXEC_DEMAND  1u
#define V2_R61_CB_RAW_REUSE 2u
#define V2_R61_LATE_IP      4u
// These optimizations default to enabled.
uint32_t shaderGpucR69OffMask(void);
#define V2_R69_MIN_BUF_SIZE   1u
#define V2_R69_MUL_LEGACY_EXT 2u
#define V2_R69_ATOM_U32_ONLY  4u
#define V2_R69_NATIVE_F16     8u
#define V2_R69_DXIL_FMF       16u

// Pipeline stages
int      gpuc2Build(const C *c, V2Func *fn);
int      gpuc2Verify(const V2Func *fn, char *err, size_t err_sz);
void     gpuc2Optimize(V2Func *fn);
void     gpuc2ReoptMulLegacy(V2Func *fn, const BindPlan *bp, const VariantProof *vp);
// Remove interpolation tokens after optimization and reject observed intermediate results in strict mode.
int      gpuc2FinalizeInterpF16(V2Func *fn, char why[160]);
void     gpuc2WaveScopeCluster(V2Func *fn);
int      gpuc2EmitBound(V2Func *fn, const BindPlan *bp, const VariantProof *vp, Text *out, gpuReflect *r, char why[160]);
// Move interpolation setup down to its first safe use and leave the text intact on failure.
int      gpuc2LateIpSplice(Text *t, size_t at, const uint8_t planes[32], const uint32_t modes[32], unsigned *n_planes);

// Top-level integration hook called from compile.c
int      gpuc2Enabled(const gpuProgram *p, const gpuOptions *o);
int      gpuc2MscEnabled(const gpuProgram *p, const gpuOptions *o);
int      gpuc2TranslateFromCtx(const C *c, char **text, size_t *n, gpuReflect *r, char why[160]);
int      gpuc2TranslateBoundFromCtx(const C *c, const VariantProof *vp, char **text, size_t *n, gpuReflect *r, BindPlan *bp_out, char why[160]);
int      gpuc2CompileMscFromCtx(const C *c, const VariantProof *vp, uint8_t **out_mlib, size_t *out_mlib_len,
                                void **out_abi, uint32_t *out_abi_bytes,
                                gpuReflect *r, BindPlan *bp_out, char why[160]);

#endif
