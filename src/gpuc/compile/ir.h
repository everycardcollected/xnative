// L3b-0 minimal typed SSA IR scaffold over gpuc's decoded RDNA2 CFG (Op[] + Block[]).
// Pure C23, arena-backed, deterministic IDs, self-verifying SSA dominance & CFG invariants.
#ifndef XNATIVE_GPUC_IR_H
#define XNATIVE_GPUC_IR_H

#include <stddef.h>
#include <stdint.h>

typedef enum {
  IR_T_VOID = 0,
  IR_T_U32,
  IR_T_F32,
  IR_T_F16,
  IR_T_U64,
  IR_T_BOOL,
  IR_T_VEC4,
  IR_T_WINBASE,
  IR_T_BUFDESC,
  IR_T_VIEW
} IrType;

typedef enum {
  IR_PARAM = 0, // Entry live-in register value (block 0)
  IR_PHI,       // SSA block join (strictly at top of block; nargs == block.nprev)
  IR_CONST,     // Inline / literal constant
  IR_SALU,      // Scalar ALU / move / compare (SOP1/2/K/C/P)
  IR_VALU,      // Vector ALU (VOP1/2/C/3/3P)
  IR_SMEM,      // Scalar memory load
  IR_VMEM,      // Vector buffer / global / flat memory op
  IR_IMG,       // Image / sampler / BVH op
  IR_LDS,       // Local data share op
  IR_INTERP,    // Pixel attribute interpolation
  IR_EXPORT,    // Vertex / mesh / pixel export
  IR_BARRIER,   // Barrier / fence / waitcnt / sendmsg
  IR_JUMP,      // Unconditional block terminator (1 succ)
  IR_BRANCH,    // Conditional block terminator (2 succs)
  IR_END        // Shader exit terminator (0 succs)
} IrOpKind;

enum {
  IR_F_UNIFORM  = 1u << 0,
  IR_F_DESC32   = 1u << 1,
  IR_F_MULLEG   = 1u << 2,
  IR_F_COHERENT = 1u << 3,
  IR_F_SIDE_FX  = 1u << 4,
};

typedef uint32_t IrVal;
#define IR_VAL_NONE 0xffffffffu

typedef struct {
  uint32_t id;        // Dense instruction index within GpucIr.inst[]
  uint32_t block;     // Owning block index (< GpucIr.nblock)
  uint32_t pos;       // Ordinal position within owning block
  uint32_t src_op;    // Source C.op[] index (UINT32_MAX for synthetic PARAM/PHI/JUMP)
  uint8_t  kind;      // IrOpKind
  uint8_t  type;      // IrType
  uint16_t flags;     // IR_F_*
  uint16_t reg;       // Associated guest scalar register (for PARAM/PHI/def tracking)
  uint16_t nargs;     // Number of operands in ir->arg_pool[arg_off .. arg_off+nargs)
  uint32_t arg_off;   // Offset into GpucIr.arg_pool[] (and phi_blk_pool[] when IR_PHI)
  IrVal    dst;       // Defined SSA value ID (IR_VAL_NONE if IR_T_VOID)
} IrInst;

typedef struct {
  uint32_t id;        // Matches Block index in C.block[]
  int32_t  idom;      // Immediate dominator block index (-1 if unreachable)
  int32_t  rpo;       // Reverse post-order index (-1 if unreachable)
  uint8_t  reachable; // 1 if reachable from entry block 0
  uint8_t  header;    // 1 if loop header
  uint8_t  nsucc;     // 0, 1, or 2
  uint8_t  _pad;
  int32_t  succ[2];
  uint32_t pred_off;  // Offset into GpucIr.pred_pool[]
  uint32_t npred;
  uint32_t first_phi; // Index in inst_order[] of first Phi (or inst_count)
  uint32_t nphi;
  uint32_t inst_off;  // Offset into GpucIr.blk_insts[] (Phis first, then body, then terminator)
  uint32_t ninst;
} IrBlock;

typedef struct {
  IrBlock  *blocks;
  uint32_t  nblock;
  uint32_t *rpo_order;
  uint32_t  nrpo;
  int       reducible;

  IrInst   *insts;
  uint32_t  ninst, cap_inst;

  uint32_t *def_inst; // def_inst[val] = instruction ID defining val (UINT32_MAX if invalid)
  uint32_t  nval, cap_val;

  IrVal    *arg_pool;
  uint32_t *phi_blk_pool; // Parallel to arg_pool for IR_PHI predecessor block IDs
  uint32_t  narg, cap_arg;

  int32_t  *pred_pool;
  uint32_t  npred_pool;

  uint32_t *blk_insts; // Flattened per-block instruction IDs (Phis -> body -> terminator)
  uint32_t  nblk_insts;

  // Diagnostic / blueprint counters
  uint32_t  n_phi, n_mulleg, n_desc32, n_uniform_salu;
} GpucIr;

// Build typed scalar-SSA IR over C's already-analyzed CFG (Op[], Block[], idom, uni).
// Returns 0 on success, non-zero on OOM or malformed CFG.
int gpucIrBuild(const void *c_ctx, GpucIr *ir);

// Verify all 6 SSA & CFG structural invariants (returns 0 on valid IR, non-zero + diagnostic on violation).
int gpucIrVerify(const GpucIr *ir, char *err, size_t err_sz);

// Compute a deterministic 64-bit structural FNV-1a digest of the IR (invariant across runs).
uint64_t gpucIrHash(const GpucIr *ir);

// Free all memory owned by GpucIr.
void gpucIrFree(GpucIr *ir);

// High-level entry point for tests/tools: run decode + CFG flow + SSA IR build & verify.
// Returns 0 (GPU_OK) on success, non-zero + diagnostic in `why` on failure.
int gpuBuildIr(const void *gpu_prog, const void *gpu_opts, GpucIr *ir, char why[160]);

#endif
