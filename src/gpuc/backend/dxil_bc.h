// dxil_bc.h: Clean, self-contained LLVM 3.7 DXIL SM 6.6 bitcode builder & DXBC container writer.
#ifndef XNATIVE_GPUC_DXIL_BC_H
#define XNATIVE_GPUC_DXIL_BC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum { DX_STAGE_CS, DX_STAGE_PS, DX_STAGE_VS, DX_STAGE_MS } DxStage;

// Compact DXIL scalar & aggregate type IDs (matches fixed base table in dxil_bc.c).
typedef enum {
  DX_TY_VOID = 0,
  DX_TY_I1,
  DX_TY_I8,
  DX_TY_I16,
  DX_TY_I32,
  DX_TY_I64,
  DX_TY_HALF,
  DX_TY_FLOAT,
  DX_TY_I8PTR,        // i8*
  DX_TY_HANDLE,       // %dx.types.Handle = { i8* }
  DX_TY_RESPROPS,     // %dx.types.ResourceProperties = { i32, i32 }
  DX_TY_CBRET_F32,    // %dx.types.CBufRet.f32 = { float, float, float, float }
  DX_TY_CBRET_I32,    // %dx.types.CBufRet.i32 = { i32, i32, i32, i32 }
  DX_TY_RESRET_F32,   // %dx.types.ResRet.f32  = { float, float, float, float, i32 }
  DX_TY_RESRET_I32,   // %dx.types.ResRet.i32  = { i32, i32, i32, i32, i32 }
  DX_TY_DIMS,         // %dx.types.Dimensions  = { i32, i32, i32, i32 }
  DX_TY_V4I32,        // <4 x i32> (for WaveActiveBallot)
  DX_TY_CMPXCHG_I32,  // { i32, i1 } (for addrspace(3) cmpxchg)
  DX_TY_RESBIND,      // %dx.types.ResBind = { i32, i32, i32, i8 }
  DX_TY_I32PTR,       // i32* (local alloca pointer)
  DX_TY_BASE_COUNT
} DxType;

// DXIL intrinsic functions lazily declared in DxilMod.
typedef enum {
  DX_FN_THREAD_ID = 0,         // dx.op.threadId.i32(i32, i32) -> i32
  DX_FN_GROUP_ID,              // dx.op.groupId.i32(i32, i32) -> i32
  DX_FN_TID_IN_GROUP,          // dx.op.threadIdInGroup.i32(i32, i32) -> i32
  DX_FN_FLAT_TID_IN_GROUP,     // dx.op.flattenedThreadIdInGroup.i32(i32) -> i32
  DX_FN_CREATE_HANDLE_HEAP,    // dx.op.createHandleFromHeap(i32, i32, i1, i1) -> Handle
  DX_FN_CREATE_HANDLE_BINDING, // dx.op.createHandleFromBinding(i32, ResBind, i32, i1) -> Handle
  DX_FN_ANNOTATE_HANDLE,       // dx.op.annotateHandle(i32, Handle, ResProps) -> Handle
  DX_FN_CB_LOAD_F32,           // dx.op.cbufferLoadLegacy.f32(i32, Handle, i32) -> CBufRet.f32
  DX_FN_CB_LOAD_I32,           // dx.op.cbufferLoadLegacy.i32(i32, Handle, i32) -> CBufRet.i32
  DX_FN_TEX_LOAD_F32,          // dx.op.textureLoad.f32(i32, Handle, i32, i32, i32, i32, i32, i32, i32) -> ResRet.f32
  DX_FN_TEX_LOAD_I32,          // dx.op.textureLoad.i32(...) -> ResRet.i32
  DX_FN_TEX_STORE_F32,         // dx.op.textureStore.f32(i32, Handle, i32, i32, i32, f32, f32, f32, f32, i8) -> void
  DX_FN_TEX_STORE_I32,         // dx.op.textureStore.i32(i32, Handle, i32, i32, i32, i32, i32, i32, i32, i8) -> void
  DX_FN_SAMPLE_LEVEL_F32,      // dx.op.sampleLevel.f32(i32, Handle, Handle, f32, f32, f32, f32, i32, i32, i32, f32) -> ResRet.f32
  DX_FN_SAMPLE_GRAD_F32,       // dx.op.sampleGrad.f32(i32, Handle, Handle, f32, f32, f32, f32, i32, i32, i32, f32, f32, f32, f32, f32, f32, f32) -> ResRet.f32
  DX_FN_SAMPLE_CMP_LZ_F32,     // dx.op.sampleCmpLevelZero.f32(i32, Handle, Handle, f32, f32, f32, f32, i32, i32, i32, f32) -> ResRet.f32
  DX_FN_TEX_GATHER_F32,        // dx.op.textureGather.f32(i32, Handle, Handle, f32, f32, f32, f32, i32, i32, i32) -> ResRet.f32
  DX_FN_TEX_GATHER_I32,        // dx.op.textureGather.i32(i32, Handle, Handle, f32, f32, f32, f32, i32, i32, i32) -> ResRet.i32
  DX_FN_TEX_GATHER_CMP_F32,    // dx.op.textureGatherCmp.f32(i32, Handle, Handle, f32, f32, f32, f32, i32, i32, i32, f32) -> ResRet.f32
  DX_FN_GET_DIMS,              // dx.op.getDimensions(i32, Handle, i32) -> Dimensions
  DX_FN_RAW_BUF_LOAD_I32,      // dx.op.rawBufferLoad.i32(i32, Handle, i32, i32, i8, i32) -> ResRet.i32
  DX_FN_RAW_BUF_STORE_I32,     // dx.op.rawBufferStore.i32(i32, Handle, i32, i32, i32, i32, i32, i32, i8, i32) -> void
  DX_FN_RAW_BUF_STORE_I16,     // dx.op.rawBufferStore.i16(i32, Handle, i32, i32, i16, i16, i16, i16, i8, i32) -> void
  DX_FN_RAW_BUF_STORE_I8,      // dx.op.rawBufferStore.i8(i32, Handle, i32, i32, i8, i8, i8, i8, i8, i32) -> void
  DX_FN_BUF_LOAD_F32,          // dx.op.bufferLoad.f32(i32, Handle, i32, i32) -> ResRet.f32
  DX_FN_BUF_LOAD_I32,          // dx.op.bufferLoad.i32(i32, Handle, i32, i32) -> ResRet.i32
  DX_FN_BUF_STORE_F32,         // dx.op.bufferStore.f32(i32, Handle, i32, i32, f32, f32, f32, f32, i8) -> void
  DX_FN_BUF_STORE_I32,         // dx.op.bufferStore.i32(i32, Handle, i32, i32, i32, i32, i32, i32, i8) -> void
  DX_FN_UNARY_F32,             // dx.op.unary.f32(i32, f32) -> f32
  DX_FN_UNARY_F16,             // dx.op.unary.f16(i32, half) -> half
  DX_FN_IS_SPECIAL_F32,        // dx.op.isSpecialFloat.f32(i32, f32) -> i1
  DX_FN_UNARY_BITS_I32,        // dx.op.unaryBits.i32(i32, i32) -> i32
  DX_FN_BINARY_F32,            // dx.op.binary.f32(i32, f32, f32) -> f32
  DX_FN_BINARY_I32,            // dx.op.binary.i32(i32, i32, i32) -> i32
  DX_FN_TERTIARY_F32,          // dx.op.tertiary.f32(i32, f32, f32, f32) -> f32
  DX_FN_TERTIARY_I32,          // dx.op.tertiary.i32(i32, i32, i32, i32) -> i32
  DX_FN_F32_TO_F16,            // dx.op.legacyF32ToF16(i32, f32) -> i32
  DX_FN_F16_TO_F32,            // dx.op.legacyF16ToF32(i32, i32) -> f32
  DX_FN_WAVE_LANE_IDX,         // dx.op.waveGetLaneIndex(i32) -> i32
  DX_FN_WAVE_ANY_TRUE,         // dx.op.waveActiveAnyTrue(i32, i1) -> i1
  DX_FN_WAVE_ALL_TRUE,         // dx.op.waveActiveAllTrue(i32, i1) -> i1
  DX_FN_WAVE_BALLOT,           // dx.op.waveActiveBallot(i32, i1) -> <4 x i32>
  DX_FN_WAVE_READ_LANE_I32,    // dx.op.waveReadLaneAt.i32(i32, i32, i32) -> i32
  DX_FN_WAVE_READ_FIRST_I32,   // dx.op.waveReadLaneFirst.i32(i32, i32) -> i32
  DX_FN_WAVE_PREFIX_CNT,       // dx.op.wavePrefixBitCount(i32, i1) -> i32
  DX_FN_WAVE_ACTIVE_OP_I32,    // dx.op.waveActiveOp.i32(i32, i32, i8, i8) -> i32
  DX_FN_WAVE_ACTIVE_OP_F32,    // dx.op.waveActiveOp.f32(i32, f32, i8, i8) -> f32
  DX_FN_WAVE_ACTIVE_BIT_I32,   // dx.op.waveActiveBit.i32(i32, i32, i8) -> i32
  DX_FN_BARRIER,               // dx.op.barrier(i32, i32) -> void
  DX_FN_ATOMIC_BINOP_I32,      // dx.op.atomicBinOp.i32(i32, Handle, i32, i32, i32, i32, i32) -> i32
  DX_FN_ATOMIC_CMPXCHG_I32,    // dx.op.atomicCompareExchange.i32(i32, Handle, i32, i32, i32, i32, i32) -> i32
  // Pixel shader (ps_6_6) intrinsics
  DX_FN_LOAD_INPUT_F32,        // dx.op.loadInput.f32(i32, i32, i32, i8, i32) -> float
  DX_FN_LOAD_INPUT_F16,        // dx.op.loadInput.f16(i32, i32, i32, i8, i32) -> half
  DX_FN_LOAD_INPUT_I32,        // dx.op.loadInput.i32(i32, i32, i32, i8, i32) -> i32
  DX_FN_STORE_OUTPUT_F32,      // dx.op.storeOutput.f32(i32, i32, i32, i8, float) -> void
  DX_FN_STORE_OUTPUT_I32,      // dx.op.storeOutput.i32(i32, i32, i32, i8, i32) -> void
  DX_FN_SAMPLE_F32,            // dx.op.sample.f32(i32, Handle, Handle, f32, f32, f32, f32, i32, i32, i32, f32) -> ResRet.f32
  DX_FN_SAMPLE_BIAS_F32,       // dx.op.sampleBias.f32(i32, Handle, Handle, f32, f32, f32, f32, i32, i32, i32, f32, f32) -> ResRet.f32
  DX_FN_SAMPLE_CMP_F32,        // dx.op.sampleCmp.f32(i32, Handle, Handle, f32, f32, f32, f32, i32, i32, i32, f32, f32) -> ResRet.f32
  DX_FN_CALC_LOD,              // dx.op.calculateLOD.f32(i32, Handle, Handle, f32, f32, f32, i1) -> float
  DX_FN_DISCARD,               // dx.op.discard(i32, i1) -> void
  DX_FN_COVERAGE,              // dx.op.coverage.i32(i32) -> i32
  DX_FN_IS_HELPER_LANE,        // dx.op.isHelperLane.i1(i32) -> i1
  DX_FN_QUAD_READ_LANE_I32,    // dx.op.quadReadLaneAt.i32(i32, i32, i32) -> i32
  DX_FN_QUAD_OP_I32,           // dx.op.quadOp.i32(i32, i32, i8) -> i32: 0 across x, 1 across y, 2 across both
  DX_FN_SET_MESH_OUTPUT_COUNTS,
  DX_FN_EMIT_INDICES,
  DX_FN_STORE_VERTEX_F32,
  DX_FN_STORE_VERTEX_I32,
  DX_FN_STORE_VERTEX_F16,
  DX_FN_STORE_OUTPUT_F16,
  // Inline triangle queries. The backend must independently validate the
  // resource binding, flags, callback semantics and all live results.
  DX_FN_RQ_ALLOC,
  DX_FN_RQ_TRACE,
  DX_FN_RQ_PROCEED,
  DX_FN_RQ_COMMIT,
  DX_FN_RQ_UINT,
  DX_FN_RQ_BOOL,
  DX_FN_RQ_FLOAT,
  DX_FN_RQ_VECTOR,
  DX_FN_RQ_MATRIX,
  // R86-26: 64-bit typed-texture atomic (RWTexture2D<uint64_t>, result unused; MSC 4.0.4 lowers it to
  // air.atomic_{max,min}_explicit_texture_2d.u.v4i64). Appended last so no other declaration order changes.
  DX_FN_ATOMIC_BINOP_I64,      // dx.op.atomicBinOp.i64(i32, Handle, i32, i32, i32, i32, i64) -> i64
  // R86-69B: native binary16 (half) DXIL math intrinsics (appended last so OFF-toggle decl order never changes).
  DX_FN_BINARY_F16,            // dx.op.binary.f16(i32, half, half) -> half
  DX_FN_TERTIARY_F16,          // dx.op.tertiary.f16(i32, half, half, half) -> half
  DX_FN_COUNT
} DxIntrinsic;

// LLVM 3.7 FastMathFlags bit layout for FUNC_CODE_INST_BINOP operand 3.
// NEVER set DX_FMF_UNSAFE_ALGEBRA (0x1), DX_FMF_NO_NANS (0x2), or DX_FMF_NO_INFS (0x4)!
// In LLVM 3.7, FastMathFlags::setUnsafeAlgebra() (bit 0) is decoded by bitcode readers
// (including MSC's DXIL reader) as full `fast`, implicitly enabling NoNaNs and NoInfs.
// Keeping bit 0 clear (0x18 = NSZ | ARCP) preserves IEEE NaN/Inf propagation while still
// powering internal DXIL CSE folds (which only require NSZ) and safe reciprocal/nsz opts.
enum {
  DX_FMF_UNSAFE_ALGEBRA   = 1u << 0, // 0x01 (forbidden in LLVM 3.7: implies NoNaNs + NoInfs)
  DX_FMF_NO_NANS          = 1u << 1, // 0x02 (forbidden)
  DX_FMF_NO_INFS          = 1u << 2, // 0x04 (forbidden)
  DX_FMF_NO_SIGNED_ZEROS  = 1u << 3, // 0x08
  DX_FMF_ALLOW_RECIPROCAL = 1u << 4, // 0x10
  DX_FMF_SAFE_FAST        = DX_FMF_NO_SIGNED_ZEROS | DX_FMF_ALLOW_RECIPROCAL, // 0x18
};

// LLVM 3.7 BinOp codes
enum {
  DX_BIN_ADD  = 0, DX_BIN_SUB  = 1, DX_BIN_MUL  = 2,
  DX_BIN_UDIV = 3, DX_BIN_SDIV = 4, DX_BIN_UREM = 5, DX_BIN_SREM = 6,
  DX_BIN_SHL  = 7, DX_BIN_LSHR = 8, DX_BIN_ASHR = 9,
  DX_BIN_AND  = 10, DX_BIN_OR  = 11, DX_BIN_XOR = 12,
};

// LLVM 3.7 Cast codes
enum {
  DX_CAST_TRUNC   = 0, DX_CAST_ZEXT    = 1, DX_CAST_SEXT    = 2,
  DX_CAST_FPTOUI  = 3, DX_CAST_FPTOSI  = 4, DX_CAST_UITOFP  = 5, DX_CAST_SITOFP = 6,
  DX_CAST_FPTRUNC = 7, DX_CAST_FPEXT   = 8, DX_CAST_BITCAST = 11,
};

// LLVM 3.7 Cmp2 predicates
enum {
  DX_FCMP_OEQ = 1, DX_FCMP_OGT = 2, DX_FCMP_OGE = 3, DX_FCMP_OLT = 4, DX_FCMP_OLE = 5, DX_FCMP_ONE = 6, DX_FCMP_ORD = 7,
  DX_FCMP_UNO = 8, DX_FCMP_UEQ = 9, DX_FCMP_UGT = 10, DX_FCMP_UGE = 11, DX_FCMP_ULT = 12, DX_FCMP_ULE = 13, DX_FCMP_UNE = 14,
  DX_ICMP_EQ = 32, DX_ICMP_NE = 33, DX_ICMP_UGT = 34, DX_ICMP_UGE = 35, DX_ICMP_ULT = 36, DX_ICMP_ULE = 37,
  DX_ICMP_SGT = 38, DX_ICMP_SGE = 39, DX_ICMP_SLT = 40, DX_ICMP_SLE = 41,
};

// DXBC SFI0 feature bits (DXIL::ShaderFeatureInfo_*). The shader flags
// attached to dx.entryPoints are a different encoding. In particular, bit
// 20 in SFI0 means inline ray tracing, not 64-bit integer arithmetic.
enum {
  DX_SFI_VPRT_ANY_STAGE     = 1ull << 10,
  DX_SFI_WAVE_OPS           = 1ull << 14,
  DX_SFI_INT64_OPS          = 1ull << 15,
  DX_SFI_BARYCENTRICS       = 1ull << 17,
  DX_SFI_NATIVE_16BIT       = 1ull << 18,
  DX_SFI_RAYTRACING_1_1     = 1ull << 20,
  DX_SFI_ATOMIC_INT64_TYPED = 1ull << 22, // AtomicInt64OnTypedResource (R86-26)
  DX_SFI_RES_HEAP_INDEXING  = 1ull << 25,
  DX_SFI_SAMP_HEAP_INDEXING = 1ull << 26,
};

// Value handle: bit 31 = 1 -> global constant index; bit 31 = 0 -> instruction index.
typedef uint32_t DxVal;
#define DX_VAL_NONE  0xffffffffu
#define DX_VAL_CONST 0x80000000u

typedef struct DxilMod DxilMod;

DxilMod *dxilModCreate(uint32_t gx, uint32_t gy, uint32_t gz, uint32_t wave_size);
DxilMod *dxilModCreatePixel(uint32_t early_z);
DxilMod *dxilModCreateVertex(void);
DxilMod *dxilModCreateMesh(uint32_t threads, uint32_t verts, uint32_t prims, uint32_t topology);
void     dxilModFree(DxilMod *m);
void     dxilAddSfi0(DxilMod *m, uint64_t flag);
void     dxilWaveHelpers(DxilMod *m);   // group questions of a pixel shader hear helper pixels too, as on the console

// Pixel shader input/output signatures (ps_6_6)
// comp_ty: 4=I32, 5=U32, 8=F16, 9=F32
// sys_val: 0=Arbitrary, 3=SV_Position, 13=SV_IsFrontFace, 14=SV_Coverage, 16=SV_Target, 17=SV_Depth, 20=SV_StencilRef
// interp:  0=Undef, 1=Constant, 2=Linear, 3=LinearCentroid, 4=LinearNopersp, 5=LinearNoperspCentroid, 6=LinearSample, 7=LinearNoperspSample
uint32_t dxilAddInputSig(DxilMod *m, const char *sem, uint32_t sem_idx, uint8_t comp_ty, uint8_t sys_val,
                         uint8_t interp, uint8_t cols, int32_t start_row, int8_t start_col, uint32_t usage_mask);
uint32_t dxilAddOutputSig(DxilMod *m, const char *sem, uint32_t sem_idx, uint8_t comp_ty, uint8_t sys_val,
                          uint8_t cols, int32_t start_row, int8_t start_col, uint32_t usage_mask);
void     dxilSetPsFlags(DxilMod *m, uint64_t ps_flags);

// Local i32 stack alloca (promoted to SSA by MSC mem2reg; used for PS outputs & valid_ tracking)
DxVal    dxilAllocaI32(DxilMod *m);
DxVal    dxilLoadI32(DxilMod *m, DxVal ptr);
void     dxilStoreI32(DxilMod *m, DxVal ptr, DxVal val);

// Constants
DxVal dxilConstI1(DxilMod *m, bool v);
DxVal dxilConstI8(DxilMod *m, uint8_t v);
DxVal dxilConstI16(DxilMod *m, uint16_t v);
DxVal dxilConstI32(DxilMod *m, uint32_t v);
DxVal dxilConstI64(DxilMod *m, uint64_t v);
DxVal dxilConstF32(DxilMod *m, float v);
DxVal dxilConstF32Bits(DxilMod *m, uint32_t bits);
DxVal dxilConstF16Bits(DxilMod *m, uint16_t bits);
DxVal dxilConstUndef(DxilMod *m, DxType ty);
DxVal dxilConstResProps(DxilMod *m, uint32_t w0, uint32_t w1);
DxVal dxilConstResBind(DxilMod *m, uint32_t lo, uint32_t hi, uint32_t space, uint8_t cls);
void  dxilEnableRootCb0(DxilMod *m, uint32_t size_bytes);

// Basic blocks
uint32_t dxilAddBlock(DxilMod *m);
void     dxilSetBlock(DxilMod *m, uint32_t bb);
uint32_t dxilCurBlock(const DxilMod *m);

// LLVM 3.7 AtomicRMW binop codes (for groupshared addrspace(3))
enum {
  DX_RMW_XCHG = 0, DX_RMW_ADD = 1, DX_RMW_SUB = 2, DX_RMW_AND = 3,
  DX_RMW_NAND = 4, DX_RMW_OR  = 5, DX_RMW_XOR = 6,
  DX_RMW_MAX  = 7, DX_RMW_MIN = 8, DX_RMW_UMAX = 9, DX_RMW_UMIN = 10,
};

// Module-level .rodata constant array & groupshared LDS array
int   dxilSetRodata(DxilMod *m, const uint32_t *words, uint32_t nwords);
DxVal dxilRodataLoad(DxilMod *m, DxVal word_idx);
int   dxilSetLdsWords(DxilMod *m, uint32_t nwords);
DxVal dxilLdsLoad(DxilMod *m, DxVal word_idx);
void  dxilLdsStore(DxilMod *m, DxVal word_idx, DxVal val);
DxVal dxilLdsAtomic(DxilMod *m, uint32_t rmw_op, DxVal word_idx, DxVal val);
DxVal dxilLdsCmpxchg(DxilMod *m, DxVal word_idx, DxVal cmp_val, DxVal new_val);

// Instruction emitters (appended to current block; PHIs automatically emitted first in block!)
DxVal dxilBinop(DxilMod *m, DxType ty, uint32_t op, DxVal a, DxVal b, uint32_t flags);
DxVal dxilCast(DxilMod *m, DxType dst_ty, uint32_t cast_op, DxVal a);
DxVal dxilCmp(DxilMod *m, uint32_t pred, DxVal a, DxVal b);
DxVal dxilSelect(DxilMod *m, DxType ty, DxVal cond, DxVal tv, DxVal fv);
extern _Thread_local uint32_t g_dxil_diag_nsel;   // R86-61 diagnostics: selects requested via dxilSelect
DxVal dxilPhi(DxilMod *m, DxType ty);
void  dxilPhiAdd(DxilMod *m, DxVal phi, DxVal val, uint32_t pred_bb);
DxVal dxilExtract(DxilMod *m, DxType elem_ty, DxVal agg, uint32_t idx);
DxVal dxilExtractElem(DxilMod *m, DxType elem_ty, DxVal vec, DxVal idx);
DxVal dxilCall(DxilMod *m, DxIntrinsic fn, const DxVal *args, uint32_t nargs);
void  dxilBr(DxilMod *m, uint32_t dst_bb);
void  dxilCondBr(DxilMod *m, DxVal cond, uint32_t true_bb, uint32_t false_bb);
void  dxilRetVoid(DxilMod *m);

// Route all paths through an isolated exchange in a mesh program without loops; with loops=1 also beside one (the exchange itself never in it).
// Both control-flow transforms return nonzero on success.
int dxilMeshGate(DxilMod *m, uint32_t gate, int loops);
int dxilConvergeRetiredWaves(DxilMod *m);
// One yes/no or mask question of a 64-lane wave that runs as two SIMD groups: each half writes a word, all meet, everybody reads both words. at: the sum that makes the place of the own word (its
// second argument is the start), lo, hi: the two reads, meet, again: the barrier before the reads and the one behind them.
typedef struct { DxVal at, lo, hi; uint32_t meet, again; } DxAsk;
uint32_t dxilInstCount(const DxilMod *m);
uint32_t dxilLdsWords(const DxilMod *m);
int dxilAskOnce(DxilMod *m, const DxAsk *ask, uint32_t n, uint32_t base, uint32_t *kept);
int dxilCountRetiredWaves(DxilMod *m, uint32_t start, uint32_t waves, uint32_t base);
uint32_t dxilBlocks(const DxilMod *m);

// R86-47b / R86-69B: exact per-basic-block value numbering + optional pack16 & FMF algebraic folds (see dxil_bc.c).
// Run once, after all emission and CFG transforms, right before dxilSerialize. Returns 0 on success.
enum {
  DXIL_CSE_PACK16   = 1u << 0, // 16-bit pack/unpack/trunc/bitcast algebraic folding (XNATIVE_GPUC_NATIVE_F16=1)
  DXIL_CSE_FMF_FOLD = 1u << 1, // FMF NoSignedZeros commutativity + safe algebraic/idempotent folds (XNATIVE_GPUC_DXIL_FMF=1)
};
void dxilSetCseFlags(DxilMod *m, uint32_t flags);
int  dxilLocalCse(DxilMod *m, uint32_t *out_removed);
int  dxilSplitHalves(DxilMod *m);   // selects and phis of 32 bits that only carry two 16-bit halves, made for each half; how many

// Serialize DXIL SM 6.6 module wrapped in a valid DXBC container.
// Caller frees *out_dxbc. Returns 0 on success.
int dxilSerialize(DxilMod *m, uint8_t **out_dxbc, size_t *out_len);

#ifdef __cplusplus
}
#endif

#endif
