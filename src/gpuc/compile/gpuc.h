// The compiler's own header. Passes: program (decode, blocks) -> use and def of every register -> liveness -> which form each scalar register
// has where (number, lane mask) -> structure -> Metal text -> Apple's compiler. One lowering per instruction serves every pass.
//
// The model: a Metal thread is a lane. Scalar registers are computed by every lane alike, vector registers are written under `if (exec)`. A
// branch of the program is taken by the whole wave, so between instructions the lanes of a wave are together and cross-lane operations are exact.
#ifndef GPUC_H
#define GPUC_H
#include "../decode.h"
int gpuFinalizeMeshLibrary(uint8_t **lib, size_t *size);
// The way from Metal text to a library when Apple's tools are not to be used (XNATIVE_METAL_TOOLS=0): set by the program that has it (xnRuntimeMetal, src/exec); without it such shaders fail.
typedef int (*ShaderSystemCompiler)(const char *text, size_t n, int fast_math, int preserve_inv, uint8_t **lib, size_t *bytes, char why[160]);
extern ShaderSystemCompiler shaderSystemCompiler;
int shaderNoMetalTools(void);   // 1 with XNATIVE_METAL_TOOLS=0
int gpuHelpLibrary(uint8_t **lib, size_t *size);
int gpuReworkLibrary(uint8_t **lib, size_t *size, int want_cut, const uint8_t *kinds, uint32_t nkinds);   // cut.h, constmem.h; 0: the library is as it was
#include <setjmp.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { char *p; size_t n, room; } Text;
void textAdd(Text *, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void textAddV(Text *, const char *fmt, va_list);

enum { R_VCC = 106, R_M0 = 124, R_NULL = 125, R_EXEC = 126, R_SCC = 128, R_COUNT = 129 }; // scalar registers; vector ones are v0..v255
typedef struct { uint64_t w[3]; } Regs;
static inline int regHas(const Regs *r, unsigned k) { return r->w[k >> 6] >> (k & 63) & 1; }
static inline void regPut(Regs *r, unsigned k) { r->w[k >> 6] |= 1ull << (k & 63); }
enum { ASK_ANY = 1, ASK_FIRST = 2, ASK_VCC = 4 };   // askOps: whether a mask holds any lane; the first lane's value; the same as ASK_ANY about VCC, by the branch that reads it

typedef struct { Inst i; uint32_t at; uint8_t farGetpc; Regs use, def, after, maskUse; } Op; // at: word index; after: live behind it
typedef struct {
  uint32_t at, first, count;     // ops
  int next[2], nnext;            // next[0]: taken or only; next[1]: fall through
  int *prev, nprev;
  Regs in, out, wantMaskIn;
  uint8_t kind[R_COUNT];         // of the registers live at the start: 0 not known yet, KIND_BOTH, KIND_N, KIND_M
  uint8_t exitKind[R_COUNT];
  uint8_t full[R_COUNT], exitFull[R_COUNT]; uint64_t written[4], exitWritten[4];
  uint8_t bary[256], exitBary[256];
  uint32_t exitConst[R_COUNT]; uint8_t exitConstOk[R_COUNT], loweredConst;
  uint8_t inFence, exitFence, loweredFence;
  uint8_t inLiveFence, outLiveFence;
  uint8_t inLds, exitLds, loweredLds;
  int mode, exitMode;            // MODE[7:0] and a mask of unknown bits at [15:8]; -1 before analysis reaches the block
  int rpo, idom, header, merge;  // structure
  uint8_t uni[R_COUNT], exitUni[R_COUNT]; // SGPR SIMD32-uniformity at block entry/exit
  uint8_t divBranch;                      // 1 if terminating branch may diverge across Metal SIMD32
  Regs clobberFromIdom;                   // SGPRs potentially modified on any path from idom exit to block entry
  Regs unifMaskIn, subExecIn;             // tg64: mask pairs uniform on active lanes / subset of exec at block entry
  uint8_t execNonEmptyIn;                 // tg64: ANY64(m126) proven true at block entry
  uint8_t baseSync, execBranch, localExecBranch, localVccBranch; // tg64 cross-half sync & local branch proofs
  uint8_t exitUniVcc, exitUniExec, laneExecBranch; uint32_t laneLoopAt; int laneHitTo;               // uniform exit masks & sound per-lane s_cbranch_execz/nz proof; the instruction whose question ends a loop that lanes leave one by one; the block plus one that lanes without a hit go to alone
} Block;
enum { KIND_BOTH = 1, KIND_N, KIND_M };
enum { PASS_REGS, PASS_KIND, PASS_TEXT };
enum { RT_LOOPS = 32 };   // lowered ray loops of one shader (rtNative)
enum { UNI_UNREACH = 0, UNI_UNIF = 1, UNI_DIV = 2 };

enum { WAVE_SUM_READS = 4 };
typedef struct { uint32_t from, to, read[WAVE_SUM_READS]; uint8_t high[WAVE_SUM_READS]; int n, lo, hi, label; unsigned mask; } WaveSum;   // instructions from..to are a sum over the lanes in mask of v[lo] (and v[hi] above it)
typedef struct { uint16_t *par, *blkNode, *before, *after; uint8_t *blkUsed, *creates; uint32_t n; } LaneTree;   // computePureUnguard's sets of lanes: each one's surrounding set, and the lanes at work before and behind an instruction
typedef struct {
  const gpuProgram *p;
  int wave64, dual, tg64, lossy, pixelSimd, compatRtz, fastMath, disableHwRt;
  uint32_t onlyHits;      // which ray loops (bit RtLoop.seq) are only the question "is anything hit" (rtOnlyHit)
  int rtNative;           // SHADER_OPT_RT_NATIVE: see rt.c g_rt_word
  int rtWords;            // rt_words.c: a hit's words go with the registers, there is no table
  WaveSum waveSum;                                 // wave_sum.c: the sum over the wave being written
  struct RtFollow *rtFollow; uint8_t rtHas[512];   // per instruction whose companion its result takes over; the registers with a companion (vectors from 256)
  uint64_t (*opLiveV)[4]; uint8_t *opKillsV;       // computePureUnguard: vectors some lane reads again behind an instruction; its writes leave no older value to be read
  LaneTree lanes;
  uint64_t rtTopLive[RT_LOOPS][4]; int rtTopKnown;   // rtWalkLive: the vectors some lane reads again from the top of a loop on, by the plan's numbers (rtPlanOf)
  uint32_t rtKept;        // the loops whose kept hit some read asks for
  int rtPlanOf[RT_LOOPS]; // the header block of each loop, by the plan's own numbers (rtKeptNo)
  uint64_t rtPlanned[64]; // the header blocks of the loops rtPlanWords found
  uint8_t *opStated;      // per op: 1 + the fact of its buffer description in the shader's row (statedFlow)
  int putDirect;          // a store went through g_putQ (rt.c)
  struct { int taken[2], kept[4]; } rtHits;   // reads guessed to be a hit's words (instance, triangle), and those left to the look-up, by reason (RT_HIT_)
  int rtHead[RT_LOOPS];   // the header block of each lowered loop, by RtLoop.seq (rtNative)
  unsigned waveSplit;
  int readthrough, usesRx;  // Track whether read-through is enabled and whether the shader needs its helpers.
  uint32_t rxMode;
  int rxCount;            // Count reads by kind without checking pages.
  const char *rxDesc;     // the buffer descriptor (uint4 MSL expression) of the site being lowered, or NULL (raw pointer)
  // Track the first destination and word offset of the current load and the slots waiting for a sentinel check.
  int rxVdst, rxWordOff, rxPn, rxPDecl;
  // a contiguous scalar load of > 4 dwords lowered as groups of 4 (s_load_dwordx8/x16): rxSpanG groups, this one rxSpanK
  // (poison footprints are 256 B aligned and sized, so a <= 64 B load meets one at its first or its last word)
  int rxSpanG, rxSpanK;
  const void *rxVdstOp;
  const void *rxFuseOp;   // A formatted load can check the sentinel during the fetch.
  struct { unsigned reg, n, kind, contig, sgn, buf, sc, want, form; } rxP[8];  // sc: a scalar slot (SGPRs reg..), else VGPRs
  uint64_t (*opV)[4];     // Record the vector registers used by each operation before emitting text.
  const char *rxDescName; // A shared descriptor can store the byte range known to be clear.
  int rawpages, usesRawMark;  // Track whether raw page marking is enabled and whether the shader uses it.
  int dualSourceBlend, compactAttrs;
  uint8_t uintTargets, sintTargets;        // bitmask of render targets bound with UINT / SINT pixel formats
  uint32_t extraAttrMask;                  // bitmask of extra user(aK) semantics for VS/MS to zero-emit
  uint32_t extraAttrLMask;                 // bitmask of extra user(lK) semantics for VS/MS to zero-emit
  uint32_t extraAttrHMask;                 // bitmask of extra user(hK) semantics for VS/MS to zero-emit
  uint64_t attrWidthA;                     // compact mode: 2 bits/semantic (0=skip, 1=float2, 2=float3, 3=float4)
  uint8_t  attrChan[32];                   // pixel: 4-bit channel mask read per attribute slot a0..a31
  uint32_t hasPsRtMask, psRtChanMask;      // Each render target has four live channel bits.
  uint32_t hasVfetchMap;
  uint8_t  vfetchSlot[32], vfetchInst[32];
  uint32_t vfetchStep[32];
  Op *op; uint32_t nop, ownOps;   // ownOps: 0, or from which place on op[] holds later turns of a loop written out (unroll.c)
  Block *block; int nblock;
  int *order, norder;            // blocks in reverse post order
  int pass, cur;                 // the block being lowered
  Op *now;
  uint8_t kind[R_COUNT]; int mode;
  uint32_t sconst[R_COUNT]; uint8_t sconstOk[R_COUNT];
  uint8_t vfb[256], vfnz[256], vfUpdated; // VGPR float-finiteness (<=127: |x|<=2^e, 128: finite, 255: unknown; vfnz bitflags VF_*)
  uint8_t *blkInVfb, *blkInVfl;           // Each block has 256 entries for vector register bounds and flags.
  uint8_t uni[R_COUNT], uniMask[R_COUNT], allAct[R_COUNT], entryExec[R_COUNT], vuni[256];
  uint8_t *blkInUniMask, *blkInAllAct, *blkInEntryExec, *blkInVuni;
  int hasUniform, reducible;
  struct { unsigned reg, sampler; int label; uint8_t uniform; const uint8_t *inLoop; } hrow[48];
  unsigned nhrow;
  struct { unsigned reg; int label; uint8_t isBuf, uniform; const uint8_t *inLoop; } hmem[48];
  unsigned nhmem;
  struct { unsigned reg, version; int label; uint8_t isBuf, uniform; } bmem[64];
  unsigned nbmem;
  struct { unsigned reg, version; int label; uint8_t isBuf, uniform; } dmem[128];
  unsigned ndmem, maxDwb, maxDbd;
  uint32_t usesMemory, usesFormats, usesCode, usesBvh, usesHwRt, usesDesc32Smem, shared, sharedStore, coherent;  // shared: memory other lanes see while this runs (atomics, coherent accesses)
  int ldsBoth, ldsPending;                                          // wave LDS ordering across lanes
  int fencePending;                                                 // bit 0: release pending (store when shared); bit 1: acquire pending (coherent load/atomic); bit 2: image store pending
  uint8_t plainWaits;                                               // s_waitcnt waits for loads only, as the console's does (waitsForLoadsOnly, compile.c)
  uint8_t *opLiveFence;                                             // per-op backward liveness of fence bits (computed before PASS_TEXT)
  uint8_t *opBarFlags;                                              // per-op sound barrier flags: bit 0=mem_device, bit 1=mem_texture
  uint8_t *opSmemDesc32;                                            // per-op proof: non-coherent s_load_dword* with s_hi == 0 on all CFG paths (inline 32-bit descriptor-heap fast-path via SLOAD_UPTR)
  uint8_t *opPureUnguard;                                           // per-op proof: pure lane-local ALU whose dst VGPRs are never observed on inactive lanes
  uint8_t opBarUnion;                                               // union barrier flags across all s_barrier sites (for hasDivBarrier)
  uint32_t version[R_COUNT]; struct { unsigned reg, sampler, version; int label; uint8_t uniform, hasCls; } row[64]; unsigned nrow, maxRow; uint32_t versions; // rows found in this block
  uint64_t usesKrMask, usesMrMask; // exact bitmasks of rK_ slots that actually use krK_ / mrK_
  struct { uint32_t w[4]; int cmp, id; } csam[64]; unsigned ncsam; // deduplicated constexpr samplers
  Regs usesS, usesM, usesU, wantMask, wantNum;
  Regs tgUnifMask, tgSubExec;    // tg64 current-block uniform-mask tracking during PASS_TEXT
  int hasTgLocalVcc;             // 1 if any block in tg64 has localVccBranch > 0
  int inPolyOp, trackSync, curHasSync;
  int rtBranch;                                                            // SHADER_OPT_RT_BRANCH: a lane takes the branches of a native ray text for itself where that is proven (flow.c)
  int rtFew;                                                               // a kept hit is five numbers (rt_words.c kRtChoice)
  int rtOwn;                                                               // a lane also passes by parts with a walk in them, questions about VCC and loops over one value after the other (flow.c; kRtChoice)
  uint8_t *askOps;                                                         // rtNative, while computeLaneExecBranches looks: what an op asks the wave (ASK_)
  int ldsMustGo;                                                           // rtNative: a branch was proven on the ground that rtDropLds takes the group memory out
  int whole;                     // every register is wanted at the end
  int guarded, execTrue, pureLane, inIsland, islandOps; // inside `if (exec)` / outer lane-local if(m126) / pure lane-local ALU / D2S island in dual mode
  size_t guardAt, islandAt;        // body offsets where current guarded block / D2S island starts
  Regs guardReadS, guardDefS;      // scalar regs read/written inside open guard or D2S island (for sound scalar hoisting & v_cmp coalescing)
  int guardWroteMem;               // 1 if a memory write/atomic occurred inside open guard or D2S island
  Text *emitTarget;                // non-NULL while hoisting scalar/SMEM ops before guardAt/islandAt
  Text body, decl, more;   // more: functions the body calls (rt_more.c)
  char why[160]; jmp_buf fail;
  char *scratch[4096]; int nscratch;
  uint8_t usesV[256], laneOnly[256]; uint64_t spilled[256];
  uint8_t full[R_COUNT];         // masks that have every lane the program started with
  uint64_t written[4];           // vector registers written since the start (pixel: the barycentrics must not be)
  uint8_t bary[256], planes[32];
  uint32_t attr[32], p1[256];    // pixel: how each attribute is read; what v_interp_p1 left in a register
  int kills, depthOut, stencilOut, coverageOut, posExports; uint32_t params;
  gpuReflect r;
  int barriers;                  // the program has an s_barrier
  int quads;                     // compute: sample with quad derivatives; threads numbered by 2x2 squares
  int redLabel; unsigned redReg; uint32_t redFrom; // pixel: wave reduction recognized, its register and op
  int crossLane, needDual, anyMask, usesLds, label, usesViews, usesViewCls, usesSamplers, usesUavMark, memWritten;
  int usesReadFirstLane, hasDivBarrier, usesGo, tg64Forced;
  uint32_t interp, position, exported;
  void *rtLoop; // active RtLoop* while structuring an HW-RT accelerated RayQuery loop
} C;

// --- compile.c
int gpuOnlyMark(const C *);
void gpuConstReads(uint8_t **lib, size_t *size, int text);   // metal.c
__attribute__((noreturn, format(printf, 2, 3))) void refuse(C *, const char *fmt, ...); // the first reason, with the instruction's place and name
__attribute__((format(printf, 2, 3))) char *tmp(C *, const char *fmt, ...);             // text that lives until the instruction is done
void closeGuard(C *);
void closeIsland(C *);
void emitBeforeGuard(C *, const char *s, size_t len);
void emitBeforeIsland(C *, const char *s, size_t len);
__attribute__((format(printf, 2, 3))) void emit(C *, const char *fmt, ...);             // a line where every lane comes (closes the guard)
__attribute__((format(printf, 2, 3))) void emitDual(C *, const char *fmt, ...);         // a line run for both halves in dual wave64 (closes the guard)
__attribute__((format(printf, 2, 3))) void emitLane(C *, const char *fmt, ...);         // a line for the lanes EXEC has
__attribute__((format(printf, 2, 3))) void declare(C *, const char *fmt, ...);          // a variable of the whole function
const char *vop(C *, unsigned vgpr);                                                    // a vector register's variable
const char *vopRaw(C *, unsigned vgpr);                                                 // raw array name vK (for dual cross-lane shuffles)

static inline uint32_t rev32(uint32_t x) {
  x = ((x & 0x55555555u) << 1) | ((x >> 1) & 0x55555555u);
  x = ((x & 0x33333333u) << 2) | ((x >> 2) & 0x33333333u);
  x = ((x & 0x0f0f0f0fu) << 4) | ((x >> 4) & 0x0f0f0f0fu);
  x = ((x & 0x00ff00ffu) << 8) | ((x >> 8) & 0x00ff00ffu);
  return (x << 16) | (x >> 16);
}
static inline int isIdChar(char ch) {
  return ch == '_' || (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9');
}
static inline const char *wrapAtom(C *c, const char *s) {
  int depth = 0, need = 0;
  for (const char *p = s; *p; p++) {
    if (*p == '(' || *p == '[') depth++;
    else if (*p == ')' || *p == ']') depth--;
    else if (depth == 0 && !isIdChar(*p) && *p != '<' && *p != '>') { need = 1; break; }
  }
  if (!need && s[0] == '(') {
    depth = 0;
    for (const char *p = s; *p; p++) {
      if (*p == '(') depth++;
      else if (*p == ')') { depth--; if (depth == 0 && p[1] != 0) { need = 1; break; } }
    }
  }
  return need ? tmp(c, "(%s)", s) : s;
}
static inline const char *gpuTypeName(char t) {
  return t == 'f' ? "float" : t == 'h' ? "half" : t == 'i' ? "int"
       : t == 'w' ? "ushort" : t == 's' ? "short"
       : (t == 'U' || t == 'D') ? "ulong" : t == 'L' ? "long"
       : t == 'm' ? "bool" : "uint";
}
static inline int gpuIs16(char t) { return t == 'h' || t == 'w' || t == 's'; }
static inline int isUintTarget(const C *c, unsigned k) { return c->p->export_format[k] == 7 || ((c->uintTargets >> k) & 1u); }
static inline int isSintTarget(const C *c, unsigned k) { return c->p->export_format[k] == 8 || ((c->sintTargets >> k) & 1u); }
static inline int ldsClass(const char *rest) { return !strncmp(rest, "read", 4) ? 1 : !strncmp(rest, "write", 5) ? 2 : 4; }
static inline void vmaskPut(uint64_t m[4], unsigned v) { if (v < 256u) m[v >> 6] |= 1ull << (v & 63u); }
static inline void vmaskSrc9(uint64_t m[4], unsigned code) { if (code >= 256u && code < 512u) vmaskPut(m, code - 256u); }
static inline void vmaskSrc9_64(uint64_t m[4], unsigned code) { if (code >= 256u && code < 512u) { vmaskPut(m, code - 256u); vmaskPut(m, code - 255u); } }
static inline uint64_t gpuCodeHash(const gpuProgram *p) {
  uint64_t h = 0xcbf29ce484222325ull;
  for (size_t i = 0; i < (size_t)p->words * 4u; i++) h = (h ^ ((const uint8_t *)p->code)[i]) * 0x100000001b3ull;
  return h;
}
static inline uint32_t gpuCodeHash32(const gpuProgram *p) {
  if (!p || !p->code || !p->words) return 0u;
  uint32_t fnv = 2166136261u;
  const uint8_t *cb = (const uint8_t *)p->code;
  for (size_t i = 0; i < (size_t)p->words * 4u; i++) fnv = (fnv ^ cb[i]) * 16777619u;
  return fnv;
}
static inline int atom64GlcApprox(void) {
  const char *s = getenv("XNATIVE_ATOM64_GLC_APPROX");
  return !(s && s[0] == '0' && s[1] == 0);
}

static inline int laneConstant(const Inst *inst, unsigned code, uint32_t *out) {
  if (code >= 128u && code <= 192u) { *out = code - 128u; return 1; }
  if (code >= 193u && code <= 208u) { *out = (uint32_t)(192 - (int)code); return 1; }
  if (code == 255u) { *out = inst->literal; return 1; }
  return 0;
}
static inline int inlineConstant(unsigned k, uint32_t *v) {
  static const uint32_t f[9] = {0x3f000000, 0xbf000000, 0x3f800000, 0xbf800000, 0x40000000, 0xc0000000, 0x40800000, 0xc0800000, 0x3e22f983};
  if (k >= 128 && k <= 192) return *v = k - 128, 1;
  if (k >= 193 && k <= 208) return *v = 192 - k, 1;
  if (k >= 240 && k <= 248) return *v = f[k - 240], 1;
  return 0;
}

// --- state.c: scalar registers and masks
void markS(C *, unsigned reg);
void markM(C *, unsigned reg);
const char *rdN(C *, unsigned reg);                // as a number
const char *rdM(C *, unsigned reg);                // as this lane's bit of a mask (in wave64 of the pair)
const char *rdMRaw(C *, unsigned reg);             // raw array name mK (for dual ballot/any)
void wrN(C *, unsigned reg, const char *expr);
void wrM(C *, unsigned reg, const char *expr);
void wrMInGuard(C *, unsigned reg, const char *expr);
const char *rdScc(C *);
void wrScc(C *, const char *expr);
int liveAfter(const C *, unsigned reg);
int isMask(const C *, unsigned reg);               // held as a mask and not as a number
const char *anyOf(C *, const char *mask);          // whether any lane of the wave has it
const char *src(C *, unsigned code);               // a 32-bit operand: number
const char *src64(C *, unsigned code);             // ulong
const char *src64f(C *, unsigned code);            // ulong (f64 inline constants & high-32 literal)
const char *srcM(C *, unsigned code);              // a mask operand
int srcConst(C *, unsigned code, uint32_t *value); // an inline constant or the literal
int maskConst(const C *, unsigned code);           // 1: 0 or -1
void needKind(C *, unsigned reg, int kind);        // at a block's end
void endBlock(C *, int next);

// --- program.c, flow.c, structure.c, rt.c
void programRead(C *);
int programUnroll(C *);     // unroll.c: 1 when a loop was written out
void computeLdsFlow(C *);
void flow(C *);
void tg64StepUnifMask(C *, const Op *, Regs *unif, Regs *sub, uint8_t *execNE, int emitText);
int isPolyMaskOp(const C *, const Op *, unsigned *dst, unsigned *s0, unsigned *s1, int *nsrc, int *is_saveexec);
int computeDominators(C *);
void uniStep(const C *, const Op *, uint8_t uni[R_COUNT], uint8_t uniMask[R_COUNT], uint8_t allAct[R_COUNT], uint8_t entryExec[R_COUNT], uint8_t vuni[256]);
void vUniStepVector(const C *, const Op *, int allActExec, const uint8_t uni[R_COUNT], uint8_t uniMask[R_COUNT], uint8_t vuni[256]);
void structure(C *);
typedef struct RtLoop {
  int id;
  int seq;                // 0-based index among the lowered loops of this shader (rtEmitSeen, rtNative)
  int is32;               // 0 = 64-bit single-loop RayQuery, 1 = 32-bit two-level wave-coherent RayQuery
  int header, innerHeader, postMerge, phase2Block, bvhBlock, instBlock, triCheckBlock, triMergeBlock, backBlock;
  const uint8_t *body;    // bitmap[nblock]: the natural loop's blocks (owned by the structurer)
  uint8_t *phase12Blocks; // The hardware ray path skips these traversal blocks.
  uint8_t *steer;         // bitmap[nblock]: 0=normal, 1=force next[0], 2=force next[1] on HW RT path
  unsigned tlasLoS, tlasHiS;
  unsigned tlasBaseS, activeMaskS, instNodeS, instOffLoS, instOffHiS, flagsS;
  unsigned origV[3], dirV[3], tmaxV, tminV;
  uint8_t origIsSgpr[3], dirIsSgpr[3];
  unsigned resV;          // first of 4 dest VGPRs of image_bvh[64]_intersect_ray
  unsigned ntypeV, curNodeV, instNodeV, triNodeV, metaW0V, flagsV, stateV, timeoutV, iterV;
  int hasInstNode, hasTriNode, hasFlags, hasTimeout, hasIter, hasTminV, flagsIsSgpr, hasRayCull, metaWords, metaComp;
  int needInstNodeS, needInstOffS, needWaterfall;
  int laneWise;           // 1: every lane tests its own hit at once, no turn for each object (rtLaneTest)
  int forceOpaque, forceNonOpaque, acceptFirstHit, rayCull;
  int oneByOne;           // 1: triangles one by one from the start (rtReadsPicture)
  int onlyHit;            // 1: the whole loop is one question, "is anything hit"; hitV gets a node number that isn't 0 (rtOnlyHit)
  unsigned hitV;
  int hasStateM;          // the loop's end asks a lane mask, not a state register (rtStateMask); stateV is then 256
  unsigned stateM;
  unsigned triEntryM, savedM;
  int maskKind;           // 0 = imm 8-bit, 1 = sgpr (shifted >> 24)
  uint32_t maskVal;
  int maskLow;            // maskKind 1: the mask is the low byte (the guest shifts it up inside the loop)
} RtLoop;
int rtInLoop(const C *c);
enum { RT_NO_REG = 0xffff };
// b: only for a select, taken where its mask is clear. A load: a is its address, kind what that may hold. lane: the value comes from another lane. two: made of two nodes (2: one of them left over from before). want: some read asks for the result
typedef struct RtFollow { uint16_t dst, a, b; uint8_t kind, lane, two, want; uint64_t src; } RtFollow;   // src: which hits the address may be made of: bit l the one loop l shows, bit 32 + l the one it kept
void rtWalkLive(C *c, const struct RtLoop *loop, int nl);   // flow.c
void laneTreeFree(C *c);
int rtBlockGone(const struct RtLoop *loop, int nl, int b);
int rtTextGoes(const C *c, const struct RtLoop *loop, int nl, int u, int b);
int rtOnlyHits(const C *c, const struct RtLoop *l, const Block *u);
void rtShown(const struct RtLoop *l, uint64_t set[4]);
void rtAsked(const struct RtLoop *l, uint64_t set[4]);
void rtPlanWords(C *c);                              // rt_words.c
int rtPlanFlow(C *c, const struct RtLoop *loop, int nl);
int rtKeptNo(const C *c, int header);
int rtDoms(const C *c, int a, int b);
int waveSumPlan(const C *c, int block, uint32_t at, WaveSum *p);
int readsVector(const Op *op, unsigned v);   // flow.c
void rtMoreAll(C *c);   // rt_more.c
int waveSum(C *c);
int rtLeaveTarget(const C *c, int block);
int waveSwapWhole(const Inst *i, uint64_t use[4]);
const char *rtHitWords(C *c, unsigned lo, unsigned sa, int off, unsigned words, const char *gva);
void rtHitDeclare(const C *c, Text *t);
void rtChoose(C *c);   // rt_words.c kRtChoice
extern const char gpucRtHit[], gpucRtHitFew[];
int rtVgprs(const Inst *ins, uint64_t use[4], uint64_t def[4]);
uint8_t *rtLoopBody(const C *c, int hdr);
enum { RT_HIT_BASE, RT_HIT_WORD, RT_HIT_EARLY };   // why a read isn't guessed: address from a scalar; not one of a node's words by its form; before any loop
int rtLaneTest(const C *c, int check, int merge, const Regs *from);
int rtLaneBlock(const C *c);
unsigned rtNearLimit(const C *c, const uint8_t *inLoop, int check, int body, int merge, unsigned tmaxV, unsigned resV, unsigned stateV,
                     const uint64_t liveV[4], const Regs *liveS, const uint64_t freshV[4], const Regs *freshS);   // 256: none
uint32_t rtMaskAbove(uint32_t limit);
unsigned rtStateMask(const C *c, const uint8_t *inLoop, int guard, int tail, unsigned savedM);   // R_COUNT: none
int rtHitGuess(const C *c, unsigned lo, unsigned sa, int off, unsigned words, int *tri, int *why);
void rtQuickPut(C *c, Text *t);
int rtPutDirect(const C *c);
extern const char gpucPutQ[];
const char *rtHitTry(C *c, unsigned lo, unsigned sa, int off, unsigned words, const char *gva);
void rtEmitSeen(C *c, Text *t);
int rtBlockNow(const C *c);
int rtAnalyzeLoop(C *c, int header, const uint8_t *inLoop, RtLoop *out);
void rtEmitPreLoop(C *c, const RtLoop *rt);
void rtEmitLoopTop(C *c, const RtLoop *rt);
void rtEmitInnerTop(C *c, const RtLoop *rt);
void rtEmitTriMerge(C *c, const RtLoop *rt);
void rtEmitHelpers(C *c, Text *t);
void statedFlow(C *c);                               // stated.c
const char *statedType(C *c, unsigned rs, int typed, const char *rest, int idxen, int offen, int zeroOffset, unsigned at, int coh, unsigned *words, unsigned *row, int *store);
int rtDropLds(C *c);                                 // rtlds.c
void rtFreeLoop(RtLoop *rt);
void lowerBlock(C *, int block);                   // all but the branch
const char *branchIf(C *, int block);              // the condition of taking next[0]
void lower(C *);                                   // one instruction: c->now
int isBranch(const Inst *);
int isSetpc(const Inst *);

// --- one per family; each returns 0 when the name is not its
#define VF_NZ   1u // proven finite & non-zero (after f32 denormal flush)
#define VF_NN   2u // proven finite & non-negative (x >= 0.0f)
#define VF_POSN 4u // proven finite & strictly positive normal (x >= 2^-60)
unsigned gpucMemWriteDwords(const Inst *i);
void vFloatStepOp(const C *c, const Op *op, int mode, int fullExec, const uint32_t sconst[R_COUNT], const uint8_t sconstOk[R_COUNT], uint8_t vfb[256], uint8_t vfl[256]);
int lowerScalar(C *), lowerVector(C *), lowerLanes(C *), lowerMemory(C *), lowerLds(C *), lowerImage(C *), lowerStage(C *);
void prehoistBlockExitMem(C *c, int n);
void setMode(C *, uint32_t value, unsigned at, unsigned width);
static inline int modeKnown(const C *c, unsigned mask) { return c->mode >= 0 && !((unsigned)c->mode >> 8 & mask); }

// --- compute.c pixel.c vertex.c stage.c
int computeNeedsRounds(const C *);
const char *barrierFlagsMask(int m);
int atomicReturns(const Inst *);   // compile.c
extern int loadWaitsPlant;
static inline int waitCovers(const C *c) { return c->plainWaits ? 2 : 7; }   // the bits of fencePending a plain s_waitcnt settles
static inline int atomicPends(const C *c, const Inst *i) { return c->plainWaits && !atomicReturns(i) ? 1 : 3; }
const char *barrierFlags(const C *, int need_tg);
void computePrologue(C *, Text *), computeEpilogue(C *, Text *), pixelPrologue(C *, Text *), pixelEpilogue(C *, Text *), vertexPrologue(C *, Text *), vertexEpilogue(C *, Text *);
void conservativeOnceText(const gpuProgram *p, Text *t);
int gridLayers(const gpuProgram *p);   // vertex.c: a GPU_F_GRID_LAYERS program names a layer of its pass for each triangle; these write the member of Out and the line that sets it
void gridLayersMember(const gpuProgram *p, Text *t), gridLayersText(const gpuProgram *p, Text *t);
void conservativeVertex(C *c, Text *t, const char *nb, int clips);   // vertex.c: r and box_ of a GPU_F_CONSERVATIVE program
void conservativeCorner(C *c, Text *t, const char *half, const char *zclip, int clips);
unsigned conservativeClips(unsigned clips);
unsigned conservativeVertexClips(const gpuProgram *p, unsigned clips);   // the same for a vertex program, 0 if it needs none
int conservativeSquare(const gpuProgram *p);
void conservativeClipText(Text *t, unsigned clips);
enum { WIDE_SLICES = 3, WIDE_PRIMS = 43 };   // WIDE_SLICES = EXEC_WIDE_MESH_SLICES (exec.h); 43 triangles have 129 corners, about the 128 the game's groups have
int meshWide(const gpuProgram *p, unsigned clips, unsigned attr_bytes, unsigned raw_bytes, unsigned waves, unsigned lds_bytes, int no);   // mesh.c
void meshWideText(C *c, Text *t, int wide, unsigned clips, unsigned waves);
void meshWideEnd(Text *t, int wide, int waited);
void meshWideStart(const gpuProgram *p, Text *t, int wide, unsigned waves);
void meshPrologue(C *, Text *), meshEpilogue(C *, Text *);
void groupMacros(C *, Text *);                      // what LANE, BALLOT, SHUFFLE, FENCE and LDS_ mean in a thread group
void groupStart(C *, Text *);                       // the group memory and the numbers these need
void outputMembers(C *, Text *), outputParams(C *, Text *, const char *to, const char *from); // vertex and mesh parameters, as pixel programs read them
uint32_t compactSplitMask(const C *c);
int lowerPixel(C *), lowerVertexStage(C *), lowerMesh(C *);
void pixelStipple(Text *);
void pixelBaryArgs(Text *, unsigned modes);
void pixelBaryPlanes(Text *, const uint8_t channels[32], const uint32_t modes[32]);
void pixelBaryBase(Text *, unsigned mode_class);
void pixelBaryPlane(Text *, unsigned attr, unsigned chan, unsigned mode_class);
const char *pixelBaryValue(unsigned mode, unsigned part);
void startValues(C *, Text *, const char *(*value)(C *, const gpuInit *, unsigned));
void registers(C *, Text *);
void stagePrologue(C *, Text *), stageEpilogue(C *, Text *);
// --- metal.c
int metalCompile(const char *text, size_t n, int fast_math, int preserve_inv, uint8_t **lib, size_t *bytes, char why[160]);
extern const char gpucPrelude[], gpucApprox[], gpucMemory[], gpucFormats[], gpucImages[], gpucNative2[];
extern const char gpucRawpages[];
void rpMark(C *, int lane, const char *cond, const char *addr, const char *span, char kind);
const char *rpUavMark(C *, const char *mu, const char *row, int uniform);  // Include the ticket's slot row when tracking writes.
const char *rpRt(C *, const char *text);
// These helpers add read-through checks only when enabled.
void rxEmitHelpers(C *, Text *);
const char *rxDescHoist(C *, const char *name);  // Emit the known clear range when descriptor checks are enabled.
void rxV(C *, int lane, const char *va, const char *step, unsigned n, const char *room, const char *v);
void rxSb(C *, const char *d, const char *o, unsigned n, const char *va, const char *v);
void rxS(C *, const char *va, unsigned nb, int sgn, const char *ok, const char *v);
void rxF(C *, int kind, const char *f, const char *sel, const char *b, unsigned want, const char *v);
int rxFFuse(C *, int kind, const char *b);
void rxPFlush(C *);                          // Check the pending group of loads if any lane found a sentinel.
void rxPBefore(C *);                         // before lowering c->now: flush unless it may join the open cluster
void rxPDest(C *, unsigned dst);             // a load's first destination VGPR / SGPR (its sites' words follow in order)
void rxPNoteV(C *, unsigned v);              // Record a vector register used by the current instruction.
void rxBvh(C *, const char *cond, const char *va, const char *span);  // Check a ray traversal read.
#define NAME(c) ((c)->now->i.row->name)
#define F_(at, w) instField(&c->now->i, at, w)
#endif
