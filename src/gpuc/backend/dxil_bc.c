// dxil_bc.c: Clean, self-contained LLVM 3.7 DXIL SM 6.6 bitcode builder & DXBC container writer.
#include "dxil_bc.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ---- Bitstream writer (LSB-first, LLVM 3.7 format) ----
typedef struct {
  uint8_t *buf;
  size_t   len, cap;
  uint64_t acc;
  unsigned nbits;
  unsigned abbrev_w[16];
  size_t   blk_len_off[16];
  int      depth;
  int      oom;
} Bc;

static void bcInit(Bc *b) {
  memset(b, 0, sizeof *b);
  b->abbrev_w[0] = 2u;
  b->cap = 8192u;
  b->buf = (uint8_t *)malloc(b->cap);
  if (!b->buf) { b->oom = 1; return; }
  b->buf[0] = 'B'; b->buf[1] = 'C'; b->buf[2] = 0xC0u; b->buf[3] = 0xDEu;
  b->len = 4u;
}
static void bcByte(Bc *b, uint8_t v) {
  if (b->oom) return;
  if (b->len == b->cap) {
    size_t nc = b->cap * 2u;
    uint8_t *nb = (uint8_t *)realloc(b->buf, nc);
    if (!nb) { b->oom = 1; return; }
    b->buf = nb; b->cap = nc;
  }
  b->buf[b->len++] = v;
}
static void bcBits(Bc *b, uint64_t v, unsigned w) {
  if (b->oom || !w) return;
  uint64_t mask = (w == 64u) ? ~0ull : ((1ull << w) - 1ull);
  b->acc |= (v & mask) << b->nbits;
  b->nbits += w;
  while (b->nbits >= 8u) {
    bcByte(b, (uint8_t)(b->acc & 0xffu));
    b->acc >>= 8u;
    b->nbits -= 8u;
  }
}
static void bcVbr(Bc *b, uint64_t v, unsigned w) {
  uint64_t mask = (1ull << (w - 1u)) - 1ull;
  uint64_t cont = 1ull << (w - 1u);
  for (;;) {
    if (v <= mask) { bcBits(b, v, w); return; }
    bcBits(b, (v & mask) | cont, w);
    v >>= (w - 1u);
  }
}
static inline uint64_t bcSvbr(int64_t v) {
  uint64_t u = (uint64_t)v;
  return (v < 0) ? (((0ull - u) << 1) | 1ull) : (u << 1);
}
static void bcAlign32(Bc *b) {
  if (b->nbits) bcBits(b, 0u, 8u - b->nbits);
  while (b->len & 3u) bcByte(b, 0u);
}
static void bcEnter(Bc *b, uint32_t blk_id, unsigned new_aw) {
  bcBits(b, 1u, b->abbrev_w[b->depth]);
  bcVbr(b, blk_id, 8u);
  bcVbr(b, new_aw, 4u);
  bcAlign32(b);
  b->depth++;
  b->abbrev_w[b->depth] = new_aw;
  b->blk_len_off[b->depth] = b->len;
  for (int i = 0; i < 4; i++) bcByte(b, 0u);
}
static void bcEnd(Bc *b) {
  bcBits(b, 0u, b->abbrev_w[b->depth]);
  bcAlign32(b);
  if (!b->oom) {
    size_t off = b->blk_len_off[b->depth];
    uint32_t words = (uint32_t)((b->len - (off + 4u)) / 4u);
    memcpy(b->buf + off, &words, 4u);
  }
  b->depth--;
}
static void bcRec(Bc *b, uint32_t code, const uint64_t *ops, uint32_t n) {
  bcBits(b, 3u, b->abbrev_w[b->depth]);
  bcVbr(b, code, 6u);
  bcVbr(b, n, 6u);
  for (uint32_t i = 0; i < n; i++) bcVbr(b, ops[i], 6u);
}
static void bcRecStr(Bc *b, uint32_t code, const char *s) {
  size_t n = strlen(s);
  uint64_t ops[256];
  if (n > 256u) n = 256u;
  for (size_t i = 0; i < n; i++) ops[i] = (uint8_t)s[i];
  bcRec(b, code, ops, (uint32_t)n);
}
static void bcRecIdStr(Bc *b, uint32_t code, uint64_t id, const char *s) {
  size_t n = strlen(s);
  uint64_t ops[256];
  if (n > 255u) n = 255u;
  ops[0] = id;
  for (size_t i = 0; i < n; i++) ops[i + 1u] = (uint8_t)s[i];
  bcRec(b, code, ops, (uint32_t)(n + 1u));
}

// ---- DXBC modified MD5 hash ----
static inline uint32_t rotl32(uint32_t x, unsigned n) { return (x << n) | (x >> (32u - n)); }
static void md5Block(uint32_t st[4], const uint32_t M[16]) {
  static const uint32_t K[64] = {
    0xd76aa478u,0xe8c7b756u,0x242070dbu,0xc1bdceeeu,0xf57c0fafu,0x4787c62au,0xa8304613u,0xfd469501u,
    0x698098d8u,0x8b44f7afu,0xffff5bb1u,0x895cd7beu,0x6b901122u,0xfd987193u,0xa679438eu,0x49b40821u,
    0xf61e2562u,0xc040b340u,0x265e5a51u,0xe9b6c7aau,0xd62f105du,0x02441453u,0xd8a1e681u,0xe7d3fbc8u,
    0x21e1cde6u,0xc33707d6u,0xf4d50d87u,0x455a14edu,0xa9e3e905u,0xfcefa3f8u,0x676f02d9u,0x8d2a4c8au,
    0xfffa3942u,0x8771f681u,0x6d9d6122u,0xfde5380cu,0xa4beea44u,0x4bdecfa9u,0xf6bb4b60u,0xbebfbc70u,
    0x289b7ec6u,0xeaa127fau,0xd4ef3085u,0x04881d05u,0xd9d4d039u,0xe6db99e5u,0x1fa27cf8u,0xc4ac5665u,
    0xf4292244u,0x432aff97u,0xab9423a7u,0xfc93a039u,0x655b59c3u,0x8f0ccc92u,0xffeff47du,0x85845dd1u,
    0x6fa87e4fu,0xfe2ce6e0u,0xa3014314u,0x4e0811a1u,0xf7537e82u,0xbd3af235u,0x2ad7d2bbu,0xeb86d391u
  };
  static const uint8_t S[64] = {
    7,12,17,22,7,12,17,22,7,12,17,22,7,12,17,22,
    5,9,14,20,5,9,14,20,5,9,14,20,5,9,14,20,
    4,11,16,23,4,11,16,23,4,11,16,23,4,11,16,23,
    6,10,15,21,6,10,15,21,6,10,15,21,6,10,15,21
  };
  uint32_t A = st[0], B = st[1], C = st[2], D = st[3];
  for (unsigned i = 0; i < 64u; i++) {
    uint32_t F, g;
    if (i < 16u)      { F = (B & C) | ((~B) & D); g = i; }
    else if (i < 32u) { F = (D & B) | ((~D) & C); g = (5u * i + 1u) & 15u; }
    else if (i < 48u) { F = B ^ C ^ D;            g = (3u * i + 5u) & 15u; }
    else              { F = C ^ (B | (~D));       g = (7u * i) & 15u; }
    F += A + K[i] + M[g];
    A = D; D = C; C = B; B += rotl32(F, S[i]);
  }
  st[0] += A; st[1] += B; st[2] += C; st[3] += D;
}
static void dxbcHash(const uint8_t *data, uint32_t len, uint8_t out[16]) {
  uint32_t st[4] = {0x67452301u, 0xefcdab89u, 0x98badcfeu, 0x10325476u};
  uint32_t pos = 0u;
  while (len - pos >= 64u) {
    uint32_t blk[16]; memcpy(blk, data + pos, 64u);
    md5Block(st, blk); pos += 64u;
  }
  uint32_t rem = len - pos;
  uint8_t tail[64]; memset(tail, 0, sizeof tail);
  if (rem) memcpy(tail, data + pos, rem);
  tail[rem] = 0x80u;
  if (rem >= 56u) {
    uint32_t blk[16]; memcpy(blk, tail, 64u); md5Block(st, blk);
    memset(tail, 0, sizeof tail);
  }
  uint32_t blk[16]; memcpy(blk, tail, 64u);
  if (rem >= 56u) { blk[0] = len * 8u; blk[15] = (len >> 1) | 1u; }
  else            { blk[14] = len * 8u; blk[15] = (len >> 1) | 1u; }
  md5Block(st, blk);
  memcpy(out, st, 16u);
}

// ---- Intrinsic descriptor table ----
typedef struct {
  const char *name;
  DxType      ret;
  uint8_t     nparams;
  DxType      params[18];
} DxFnSig;

static const DxFnSig kFnSigs[DX_FN_COUNT] = {
  [DX_FN_THREAD_ID]         = {"dx.op.threadId.i32", DX_TY_I32, 2, {DX_TY_I32, DX_TY_I32}},
  [DX_FN_GROUP_ID]          = {"dx.op.groupId.i32", DX_TY_I32, 2, {DX_TY_I32, DX_TY_I32}},
  [DX_FN_FLAT_TID_IN_GROUP] = {"dx.op.flattenedThreadIdInGroup.i32", DX_TY_I32, 1, {DX_TY_I32}},
  [DX_FN_CREATE_HANDLE_HEAP]= {"dx.op.createHandleFromHeap", DX_TY_HANDLE, 4, {DX_TY_I32, DX_TY_I32, DX_TY_I1, DX_TY_I1}},
  [DX_FN_CREATE_HANDLE_BINDING]= {"dx.op.createHandleFromBinding", DX_TY_HANDLE, 4, {DX_TY_I32, DX_TY_RESBIND, DX_TY_I32, DX_TY_I1}},
  [DX_FN_ANNOTATE_HANDLE]   = {"dx.op.annotateHandle", DX_TY_HANDLE, 3, {DX_TY_I32, DX_TY_HANDLE, DX_TY_RESPROPS}},
  [DX_FN_CB_LOAD_I32]       = {"dx.op.cbufferLoadLegacy.i32", DX_TY_CBRET_I32, 3, {DX_TY_I32, DX_TY_HANDLE, DX_TY_I32}},
  [DX_FN_TEX_LOAD_F32]      = {"dx.op.textureLoad.f32", DX_TY_RESRET_F32, 9, {DX_TY_I32, DX_TY_HANDLE, DX_TY_I32, DX_TY_I32, DX_TY_I32, DX_TY_I32, DX_TY_I32, DX_TY_I32, DX_TY_I32}},
  [DX_FN_TEX_LOAD_I32]      = {"dx.op.textureLoad.i32", DX_TY_RESRET_I32, 9, {DX_TY_I32, DX_TY_HANDLE, DX_TY_I32, DX_TY_I32, DX_TY_I32, DX_TY_I32, DX_TY_I32, DX_TY_I32, DX_TY_I32}},
  [DX_FN_TEX_STORE_F32]     = {"dx.op.textureStore.f32", DX_TY_VOID, 10, {DX_TY_I32, DX_TY_HANDLE, DX_TY_I32, DX_TY_I32, DX_TY_I32, DX_TY_FLOAT, DX_TY_FLOAT, DX_TY_FLOAT, DX_TY_FLOAT, DX_TY_I8}},
  [DX_FN_TEX_STORE_I32]     = {"dx.op.textureStore.i32", DX_TY_VOID, 10, {DX_TY_I32, DX_TY_HANDLE, DX_TY_I32, DX_TY_I32, DX_TY_I32, DX_TY_I32, DX_TY_I32, DX_TY_I32, DX_TY_I32, DX_TY_I8}},
  [DX_FN_SAMPLE_LEVEL_F32]  = {"dx.op.sampleLevel.f32", DX_TY_RESRET_F32, 11, {DX_TY_I32, DX_TY_HANDLE, DX_TY_HANDLE, DX_TY_FLOAT, DX_TY_FLOAT, DX_TY_FLOAT, DX_TY_FLOAT, DX_TY_I32, DX_TY_I32, DX_TY_I32, DX_TY_FLOAT}},
  [DX_FN_SAMPLE_GRAD_F32]   = {"dx.op.sampleGrad.f32", DX_TY_RESRET_F32, 17, {DX_TY_I32, DX_TY_HANDLE, DX_TY_HANDLE, DX_TY_FLOAT, DX_TY_FLOAT, DX_TY_FLOAT, DX_TY_FLOAT, DX_TY_I32, DX_TY_I32, DX_TY_I32, DX_TY_FLOAT, DX_TY_FLOAT, DX_TY_FLOAT, DX_TY_FLOAT, DX_TY_FLOAT, DX_TY_FLOAT, DX_TY_FLOAT}},
  [DX_FN_SAMPLE_CMP_LZ_F32] = {"dx.op.sampleCmpLevelZero.f32", DX_TY_RESRET_F32, 11, {DX_TY_I32, DX_TY_HANDLE, DX_TY_HANDLE, DX_TY_FLOAT, DX_TY_FLOAT, DX_TY_FLOAT, DX_TY_FLOAT, DX_TY_I32, DX_TY_I32, DX_TY_I32, DX_TY_FLOAT}},
  [DX_FN_TEX_GATHER_F32]    = {"dx.op.textureGather.f32", DX_TY_RESRET_F32, 10, {DX_TY_I32, DX_TY_HANDLE, DX_TY_HANDLE, DX_TY_FLOAT, DX_TY_FLOAT, DX_TY_FLOAT, DX_TY_FLOAT, DX_TY_I32, DX_TY_I32, DX_TY_I32}},
  [DX_FN_TEX_GATHER_I32]    = {"dx.op.textureGather.i32", DX_TY_RESRET_I32, 10, {DX_TY_I32, DX_TY_HANDLE, DX_TY_HANDLE, DX_TY_FLOAT, DX_TY_FLOAT, DX_TY_FLOAT, DX_TY_FLOAT, DX_TY_I32, DX_TY_I32, DX_TY_I32}},
  [DX_FN_TEX_GATHER_CMP_F32]= {"dx.op.textureGatherCmp.f32", DX_TY_RESRET_F32, 11, {DX_TY_I32, DX_TY_HANDLE, DX_TY_HANDLE, DX_TY_FLOAT, DX_TY_FLOAT, DX_TY_FLOAT, DX_TY_FLOAT, DX_TY_I32, DX_TY_I32, DX_TY_I32, DX_TY_FLOAT}},
  [DX_FN_GET_DIMS]          = {"dx.op.getDimensions", DX_TY_DIMS, 3, {DX_TY_I32, DX_TY_HANDLE, DX_TY_I32}},
  [DX_FN_RAW_BUF_LOAD_I32]  = {"dx.op.rawBufferLoad.i32", DX_TY_RESRET_I32, 6, {DX_TY_I32, DX_TY_HANDLE, DX_TY_I32, DX_TY_I32, DX_TY_I8, DX_TY_I32}},
  [DX_FN_RAW_BUF_STORE_I32] = {"dx.op.rawBufferStore.i32", DX_TY_VOID, 10, {DX_TY_I32, DX_TY_HANDLE, DX_TY_I32, DX_TY_I32, DX_TY_I32, DX_TY_I32, DX_TY_I32, DX_TY_I32, DX_TY_I8, DX_TY_I32}},
  [DX_FN_RAW_BUF_STORE_I16] = {"dx.op.rawBufferStore.i16", DX_TY_VOID, 10, {DX_TY_I32, DX_TY_HANDLE, DX_TY_I32, DX_TY_I32, DX_TY_I16, DX_TY_I16, DX_TY_I16, DX_TY_I16, DX_TY_I8, DX_TY_I32}},
  [DX_FN_RAW_BUF_STORE_I8]  = {"dx.op.rawBufferStore.i8",  DX_TY_VOID, 10, {DX_TY_I32, DX_TY_HANDLE, DX_TY_I32, DX_TY_I32, DX_TY_I8,  DX_TY_I8,  DX_TY_I8,  DX_TY_I8,  DX_TY_I8, DX_TY_I32}},
  [DX_FN_UNARY_F32]         = {"dx.op.unary.f32", DX_TY_FLOAT, 2, {DX_TY_I32, DX_TY_FLOAT}},
  [DX_FN_UNARY_F16]         = {"dx.op.unary.f16", DX_TY_HALF, 2, {DX_TY_I32, DX_TY_HALF}},
  [DX_FN_UNARY_BITS_I32]    = {"dx.op.unaryBits.i32", DX_TY_I32, 2, {DX_TY_I32, DX_TY_I32}},
  [DX_FN_BINARY_F32]        = {"dx.op.binary.f32", DX_TY_FLOAT, 3, {DX_TY_I32, DX_TY_FLOAT, DX_TY_FLOAT}},
  [DX_FN_BINARY_I32]        = {"dx.op.binary.i32", DX_TY_I32, 3, {DX_TY_I32, DX_TY_I32, DX_TY_I32}},
  [DX_FN_TERTIARY_F32]      = {"dx.op.tertiary.f32", DX_TY_FLOAT, 4, {DX_TY_I32, DX_TY_FLOAT, DX_TY_FLOAT, DX_TY_FLOAT}},
  [DX_FN_TERTIARY_I32]      = {"dx.op.tertiary.i32", DX_TY_I32, 4, {DX_TY_I32, DX_TY_I32, DX_TY_I32, DX_TY_I32}},
  [DX_FN_F32_TO_F16]        = {"dx.op.legacyF32ToF16", DX_TY_I32, 2, {DX_TY_I32, DX_TY_FLOAT}},
  [DX_FN_F16_TO_F32]        = {"dx.op.legacyF16ToF32", DX_TY_FLOAT, 2, {DX_TY_I32, DX_TY_I32}},
  [DX_FN_WAVE_LANE_IDX]     = {"dx.op.waveGetLaneIndex", DX_TY_I32, 1, {DX_TY_I32}},
  [DX_FN_WAVE_ANY_TRUE]     = {"dx.op.waveAnyTrue", DX_TY_I1, 2, {DX_TY_I32, DX_TY_I1}},
  [DX_FN_WAVE_BALLOT]       = {"dx.op.waveActiveBallot", DX_TY_V4I32, 2, {DX_TY_I32, DX_TY_I1}},
  [DX_FN_WAVE_READ_LANE_I32]= {"dx.op.waveReadLaneAt.i32", DX_TY_I32, 3, {DX_TY_I32, DX_TY_I32, DX_TY_I32}},
  [DX_FN_WAVE_READ_FIRST_I32]={"dx.op.waveReadLaneFirst.i32", DX_TY_I32, 2, {DX_TY_I32, DX_TY_I32}},
  [DX_FN_WAVE_ACTIVE_OP_I32]= {"dx.op.waveActiveOp.i32", DX_TY_I32, 4, {DX_TY_I32, DX_TY_I32, DX_TY_I8, DX_TY_I8}},
  [DX_FN_WAVE_ACTIVE_OP_F32]= {"dx.op.waveActiveOp.f32", DX_TY_FLOAT, 4, {DX_TY_I32, DX_TY_FLOAT, DX_TY_I8, DX_TY_I8}},
  [DX_FN_WAVE_ACTIVE_BIT_I32]={"dx.op.waveActiveBit.i32", DX_TY_I32, 3, {DX_TY_I32, DX_TY_I32, DX_TY_I8}},
  [DX_FN_BARRIER]           = {"dx.op.barrier", DX_TY_VOID, 2, {DX_TY_I32, DX_TY_I32}},
  [DX_FN_ATOMIC_BINOP_I32]  = {"dx.op.atomicBinOp.i32", DX_TY_I32, 7, {DX_TY_I32, DX_TY_HANDLE, DX_TY_I32, DX_TY_I32, DX_TY_I32, DX_TY_I32, DX_TY_I32}},
  [DX_FN_ATOMIC_CMPXCHG_I32]= {"dx.op.atomicCompareExchange.i32", DX_TY_I32, 7, {DX_TY_I32, DX_TY_HANDLE, DX_TY_I32, DX_TY_I32, DX_TY_I32, DX_TY_I32, DX_TY_I32}},
  [DX_FN_ATOMIC_BINOP_I64]  = {"dx.op.atomicBinOp.i64", DX_TY_I64, 7, {DX_TY_I32, DX_TY_HANDLE, DX_TY_I32, DX_TY_I32, DX_TY_I32, DX_TY_I32, DX_TY_I64}},
  [DX_FN_LOAD_INPUT_F32]    = {"dx.op.loadInput.f32", DX_TY_FLOAT, 5, {DX_TY_I32, DX_TY_I32, DX_TY_I32, DX_TY_I8, DX_TY_I32}},
  [DX_FN_LOAD_INPUT_F16]    = {"dx.op.loadInput.f16", DX_TY_HALF, 5, {DX_TY_I32, DX_TY_I32, DX_TY_I32, DX_TY_I8, DX_TY_I32}},
  [DX_FN_LOAD_INPUT_I32]    = {"dx.op.loadInput.i32", DX_TY_I32, 5, {DX_TY_I32, DX_TY_I32, DX_TY_I32, DX_TY_I8, DX_TY_I32}},
  [DX_FN_STORE_OUTPUT_F16]  = {"dx.op.storeOutput.f16", DX_TY_VOID, 5, {DX_TY_I32, DX_TY_I32, DX_TY_I32, DX_TY_I8, DX_TY_HALF}},
  [DX_FN_STORE_OUTPUT_F32]  = {"dx.op.storeOutput.f32", DX_TY_VOID, 5, {DX_TY_I32, DX_TY_I32, DX_TY_I32, DX_TY_I8, DX_TY_FLOAT}},
  [DX_FN_STORE_OUTPUT_I32]  = {"dx.op.storeOutput.i32", DX_TY_VOID, 5, {DX_TY_I32, DX_TY_I32, DX_TY_I32, DX_TY_I8, DX_TY_I32}},
  [DX_FN_SAMPLE_F32]        = {"dx.op.sample.f32", DX_TY_RESRET_F32, 11, {DX_TY_I32, DX_TY_HANDLE, DX_TY_HANDLE, DX_TY_FLOAT, DX_TY_FLOAT, DX_TY_FLOAT, DX_TY_FLOAT, DX_TY_I32, DX_TY_I32, DX_TY_I32, DX_TY_FLOAT}},
  [DX_FN_SAMPLE_BIAS_F32]   = {"dx.op.sampleBias.f32", DX_TY_RESRET_F32, 12, {DX_TY_I32, DX_TY_HANDLE, DX_TY_HANDLE, DX_TY_FLOAT, DX_TY_FLOAT, DX_TY_FLOAT, DX_TY_FLOAT, DX_TY_I32, DX_TY_I32, DX_TY_I32, DX_TY_FLOAT, DX_TY_FLOAT}},
  [DX_FN_SAMPLE_CMP_F32]    = {"dx.op.sampleCmp.f32", DX_TY_RESRET_F32, 12, {DX_TY_I32, DX_TY_HANDLE, DX_TY_HANDLE, DX_TY_FLOAT, DX_TY_FLOAT, DX_TY_FLOAT, DX_TY_FLOAT, DX_TY_I32, DX_TY_I32, DX_TY_I32, DX_TY_FLOAT, DX_TY_FLOAT}},
  [DX_FN_CALC_LOD]          = {"dx.op.calculateLOD.f32", DX_TY_FLOAT, 7, {DX_TY_I32, DX_TY_HANDLE, DX_TY_HANDLE, DX_TY_FLOAT, DX_TY_FLOAT, DX_TY_FLOAT, DX_TY_I1}},
  [DX_FN_DISCARD]           = {"dx.op.discard", DX_TY_VOID, 2, {DX_TY_I32, DX_TY_I1}},
  [DX_FN_COVERAGE]          = {"dx.op.coverage.i32", DX_TY_I32, 1, {DX_TY_I32}},
  [DX_FN_IS_HELPER_LANE]    = {"dx.op.isHelperLane.i1", DX_TY_I1, 1, {DX_TY_I32}},
  [DX_FN_QUAD_READ_LANE_I32]= {"dx.op.quadReadLaneAt.i32", DX_TY_I32, 3, {DX_TY_I32, DX_TY_I32, DX_TY_I32}},
  [DX_FN_QUAD_OP_I32]       = {"dx.op.quadOp.i32", DX_TY_I32, 3, {DX_TY_I32, DX_TY_I32, DX_TY_I8}},
  [DX_FN_SET_MESH_OUTPUT_COUNTS] = {"dx.op.setMeshOutputCounts", DX_TY_VOID, 3, {DX_TY_I32, DX_TY_I32, DX_TY_I32}},
  [DX_FN_EMIT_INDICES] = {"dx.op.emitIndices", DX_TY_VOID, 5, {DX_TY_I32, DX_TY_I32, DX_TY_I32, DX_TY_I32, DX_TY_I32}},
  [DX_FN_STORE_VERTEX_F32] = {"dx.op.storeVertexOutput.f32", DX_TY_VOID, 6, {DX_TY_I32, DX_TY_I32, DX_TY_I32, DX_TY_I8, DX_TY_FLOAT, DX_TY_I32}},
  [DX_FN_STORE_VERTEX_F16] = {"dx.op.storeVertexOutput.f16", DX_TY_VOID, 6, {DX_TY_I32, DX_TY_I32, DX_TY_I32, DX_TY_I8, DX_TY_HALF, DX_TY_I32}},
  // The query object is an i32 token in DXIL. State reads share one
  // declaration per result type and shape, selected by the opcode.
  [DX_FN_RQ_ALLOC] = {"dx.op.allocateRayQuery", DX_TY_I32, 2, {DX_TY_I32, DX_TY_I32}},
  [DX_FN_RQ_TRACE] = {"dx.op.rayQuery_TraceRayInline", DX_TY_VOID, 13,
                      {DX_TY_I32, DX_TY_I32, DX_TY_HANDLE, DX_TY_I32, DX_TY_I32,
                       DX_TY_FLOAT, DX_TY_FLOAT, DX_TY_FLOAT, DX_TY_FLOAT, DX_TY_FLOAT, DX_TY_FLOAT, DX_TY_FLOAT, DX_TY_FLOAT}},
  [DX_FN_RQ_PROCEED] = {"dx.op.rayQuery_Proceed", DX_TY_I1, 2, {DX_TY_I32, DX_TY_I32}},
  [DX_FN_RQ_COMMIT] = {"dx.op.rayQuery_CommitNonOpaqueTriangleHit", DX_TY_VOID, 2, {DX_TY_I32, DX_TY_I32}},
  [DX_FN_RQ_UINT] = {"dx.op.rayQuery_StateScalar.i32", DX_TY_I32, 2, {DX_TY_I32, DX_TY_I32}},
  [DX_FN_RQ_BOOL] = {"dx.op.rayQuery_StateScalar.i1", DX_TY_I1, 2, {DX_TY_I32, DX_TY_I32}},
  [DX_FN_RQ_FLOAT] = {"dx.op.rayQuery_StateScalar.f32", DX_TY_FLOAT, 2, {DX_TY_I32, DX_TY_I32}},
  [DX_FN_RQ_VECTOR] = {"dx.op.rayQuery_StateVector.f32", DX_TY_FLOAT, 3, {DX_TY_I32, DX_TY_I32, DX_TY_I8}},
  [DX_FN_RQ_MATRIX] = {"dx.op.rayQuery_StateMatrix.f32", DX_TY_FLOAT, 4, {DX_TY_I32, DX_TY_I32, DX_TY_I32, DX_TY_I8}},
  [DX_FN_BINARY_F16]   = {"dx.op.binary.f16", DX_TY_HALF, 3, {DX_TY_I32, DX_TY_HALF, DX_TY_HALF}},
  [DX_FN_TERTIARY_F16] = {"dx.op.tertiary.f16", DX_TY_HALF, 4, {DX_TY_I32, DX_TY_HALF, DX_TY_HALF, DX_TY_HALF}},
};

// ---- In-memory IR storage for two-phase serialization ----
typedef enum {
  CK_INT = 0, CK_FLOAT, CK_UNDEF, CK_RESPROPS, CK_RESBIND
} DxConstKind;

typedef struct {
  DxConstKind kind;
  DxType      ty;
  uint64_t    v0, v1, v2, v3;
  uint32_t    val_id;   // assigned at serialize time
} DxConst;

typedef enum {
  IK_BINOP = 0, IK_CAST, IK_CMP, IK_SELECT, IK_PHI,
  IK_EXTRACT, IK_EXTRACTELEMENT, IK_CALL, IK_BR, IK_CONDBR, IK_RET,
  IK_GEP_RO, IK_GEP_LDS, IK_LOAD_I32, IK_STORE_I32, IK_ATOMICRMW, IK_CMPXCHG,
  IK_ALLOCA_I32
} DxInstKind;

typedef struct {
  DxInstKind kind;
  DxType     ty;
  uint32_t   bb;
  uint32_t   op;        // binop/cast/cmp/intrinsic/extract_idx/dst_bb
  uint32_t   flags;     // fast-math or second bb for condbr
  uint32_t   arg_off;
  uint32_t   nargs;
  uint32_t   val_id;    // assigned at serialize time (UINT32_MAX if void)
} DxInst;

typedef struct {
  uint32_t *phis;
  uint32_t  nphi, cap_phi;
  uint32_t *insts;
  uint32_t  ninst, cap_inst;
} DxBlock;

typedef struct {
  uint32_t id;
  char     sem[24];
  uint32_t sem_idx;
  uint8_t  comp_ty;
  uint8_t  sys_val;
  uint8_t  interp;
  uint8_t  cols;
  int32_t  start_row;
  int8_t   start_col;
  uint32_t usage_mask;
} DxSigElem;

enum { DX_MAX_IN_SIGS = 64u, DX_MAX_OUT_SIGS = 64u };

struct DxilMod {
  uint32_t gx, gy, gz, wave_size;
  DxStage stage;
  uint32_t verts, prims, topology;
  uint8_t  early_z;
  uint64_t shader_flags;
  DxSigElem in_sigs[DX_MAX_IN_SIGS];
  uint32_t  n_in_sigs;
  DxSigElem out_sigs[DX_MAX_OUT_SIGS];
  uint32_t  n_out_sigs;
  uint64_t sfi0;
  uint8_t  wave_helpers;   // dxilWaveHelpers
  uint8_t  fn_used[DX_FN_COUNT];
  uint32_t fn_val_id[DX_FN_COUNT];
  uint32_t fn_type_id[DX_FN_COUNT];

  DxConst *consts;
  uint32_t nconst, cap_const;

  DxInst  *insts;
  uint32_t ninst, cap_inst;

  uint32_t *args; // DxVal or bb_id (for PHI pairs: val, pred_bb)
  uint32_t  nargs, cap_args;

  DxBlock  *blks;
  uint32_t  nblk, cap_blk;
  uint32_t  cur_bb;
  int       oom;

  // Optional module-level .rodata constant array (addrspace 0) & groupshared LDS array (addrspace 3)
  uint32_t *ro_words;
  uint32_t  ro_nwords;
  uint32_t  lds_nwords;
  uint32_t  root_cb0_bytes;
  uint32_t  cse_flags;
};

DxilMod *dxilModCreate(uint32_t gx, uint32_t gy, uint32_t gz, uint32_t wave_size) {
  DxilMod *m = (DxilMod *)calloc(1, sizeof *m);
  if (!m) return NULL;
  m->gx = gx ? gx : 1u;
  m->gy = gy ? gy : 1u;
  m->gz = gz ? gz : 1u;
  m->wave_size = wave_size;
  m->sfi0 = DX_SFI_RES_HEAP_INDEXING;
  return m;
}

DxilMod *dxilModCreatePixel(uint32_t early_z) {
  DxilMod *m = (DxilMod *)calloc(1, sizeof *m);
  if (!m) return NULL;
  m->stage = DX_STAGE_PS;
  m->early_z = early_z ? 1u : 0u;
  m->gx = m->gy = m->gz = 1u;
  m->wave_size = 32u;
  m->sfi0 = DX_SFI_RES_HEAP_INDEXING | DX_SFI_SAMP_HEAP_INDEXING; // ResourceDescriptorHeap | SamplerDescriptorHeap
  m->shader_flags = 0xC0000000ull | (early_z ? 0x8ull : 0ull);
  return m;
}

DxilMod *dxilModCreateVertex(void) {
  DxilMod *m = dxilModCreatePixel(0);
  if (m) m->stage = DX_STAGE_VS;
  return m;
}

DxilMod *dxilModCreateMesh(uint32_t threads, uint32_t verts, uint32_t prims, uint32_t topology) {
  DxilMod *m = dxilModCreate(threads, 1, 1, 32);
  if (!m) return NULL;
  m->stage = DX_STAGE_MS;
  m->verts = verts;
  m->prims = prims;
  m->topology = topology;
  m->sfi0 = DX_SFI_RES_HEAP_INDEXING | DX_SFI_SAMP_HEAP_INDEXING;
  m->shader_flags = 0xC0000000ull;
  return m;
}

uint32_t dxilAddInputSig(DxilMod *m, const char *sem, uint32_t sem_idx, uint8_t comp_ty, uint8_t sys_val,
                         uint8_t interp, uint8_t cols, int32_t start_row, int8_t start_col, uint32_t usage_mask) {
  if (!m || m->n_in_sigs >= DX_MAX_IN_SIGS) { if (m) m->oom = 1; return UINT32_MAX; }
  uint32_t id = m->n_in_sigs++;
  DxSigElem *e = &m->in_sigs[id];
  memset(e, 0, sizeof *e);
  e->id = id;
  snprintf(e->sem, sizeof e->sem, "%s", sem ? sem : "");
  e->sem_idx = sem_idx;
  e->comp_ty = comp_ty;
  e->sys_val = sys_val;
  e->interp = interp;
  e->cols = cols;
  e->start_row = start_row;
  e->start_col = start_col;
  e->usage_mask = usage_mask;
  return id;
}

uint32_t dxilAddOutputSig(DxilMod *m, const char *sem, uint32_t sem_idx, uint8_t comp_ty, uint8_t sys_val,
                          uint8_t cols, int32_t start_row, int8_t start_col, uint32_t usage_mask) {
  if (!m || m->n_out_sigs >= DX_MAX_OUT_SIGS) { if (m) m->oom = 1; return UINT32_MAX; }
  uint32_t id = m->n_out_sigs++;
  DxSigElem *e = &m->out_sigs[id];
  memset(e, 0, sizeof *e);
  e->id = id;
  snprintf(e->sem, sizeof e->sem, "%s", sem ? sem : "");
  e->sem_idx = sem_idx;
  e->comp_ty = comp_ty;
  e->sys_val = sys_val;
  e->interp = (m->stage == DX_STAGE_MS || m->stage == DX_STAGE_VS) ?
              (sys_val == 3u ? 4u : sys_val == 4u || sys_val == 5u ? 1u : 2u) : 0u;
  e->cols = cols;
  e->start_row = start_row;
  e->start_col = start_col;
  e->usage_mask = usage_mask;
  return id;
}

void dxilSetPsFlags(DxilMod *m, uint64_t ps_flags) {
  if (m) m->shader_flags |= ps_flags;
}

void dxilModFree(DxilMod *m) {
  if (!m) return;
  for (uint32_t i = 0; i < m->nblk; i++) {
    free(m->blks[i].phis);
    free(m->blks[i].insts);
  }
  free(m->blks);
  free(m->consts);
  free(m->insts);
  free(m->args);
  free(m->ro_words);
  free(m);
}

void dxilAddSfi0(DxilMod *m, uint64_t flag) {
  if (m) m->sfi0 |= flag;
}
void dxilWaveHelpers(DxilMod *m) { if (m) m->wave_helpers = 1u; }

static DxVal internConst(DxilMod *m, DxConstKind kind, DxType ty, uint64_t v0, uint64_t v1) {
  if (!m || m->oom) return DX_VAL_NONE;
  for (uint32_t i = 0; i < m->nconst; i++) {
    if (m->consts[i].kind == kind && m->consts[i].ty == ty &&
        m->consts[i].v0 == v0 && m->consts[i].v1 == v1 &&
        m->consts[i].v2 == 0ull && m->consts[i].v3 == 0ull)
      return DX_VAL_CONST | i;
  }
  if (m->nconst == m->cap_const) {
    uint32_t nc = m->cap_const ? m->cap_const * 2u : 64u;
    DxConst *p = (DxConst *)realloc(m->consts, (size_t)nc * sizeof *p);
    if (!p) { m->oom = 1; return DX_VAL_NONE; }
    m->consts = p; m->cap_const = nc;
  }
  uint32_t id = m->nconst++;
  m->consts[id] = (DxConst){ .kind = kind, .ty = ty, .v0 = v0, .v1 = v1, .val_id = UINT32_MAX };
  return DX_VAL_CONST | id;
}

DxVal dxilConstI1(DxilMod *m, bool v)           { return internConst(m, CK_INT, DX_TY_I1, v ? 1ull : 0ull, 0ull); }
DxVal dxilConstI8(DxilMod *m, uint8_t v)        { return internConst(m, CK_INT, DX_TY_I8, v, 0ull); }
DxVal dxilConstI16(DxilMod *m, uint16_t v)      { return internConst(m, CK_INT, DX_TY_I16, v, 0ull); }
DxVal dxilConstI32(DxilMod *m, uint32_t v)      { return internConst(m, CK_INT, DX_TY_I32, v, 0ull); }
DxVal dxilConstI64(DxilMod *m, uint64_t v)      { return internConst(m, CK_INT, DX_TY_I64, v, 0ull); }
DxVal dxilConstF32Bits(DxilMod *m, uint32_t b)  { return internConst(m, CK_FLOAT, DX_TY_FLOAT, b, 0ull); }
DxVal dxilConstF32(DxilMod *m, float f)         { uint32_t b; memcpy(&b, &f, 4u); return dxilConstF32Bits(m, b); }
DxVal dxilConstF16Bits(DxilMod *m, uint16_t b)  { return internConst(m, CK_FLOAT, DX_TY_HALF, b, 0ull); }
DxVal dxilConstUndef(DxilMod *m, DxType ty)     { return internConst(m, CK_UNDEF, ty, 0ull, 0ull); }
DxVal dxilConstResProps(DxilMod *m, uint32_t w0, uint32_t w1) {
  DxVal c0 = dxilConstI32(m, w0);
  DxVal c1 = dxilConstI32(m, w1);
  if (c0 == DX_VAL_NONE || c1 == DX_VAL_NONE) return DX_VAL_NONE;
  return internConst(m, CK_RESPROPS, DX_TY_RESPROPS, c0 & ~DX_VAL_CONST, c1 & ~DX_VAL_CONST);
}
DxVal dxilConstResBind(DxilMod *m, uint32_t lo, uint32_t hi, uint32_t space, uint8_t cls) {
  DxVal c0 = dxilConstI32(m, lo), c1 = dxilConstI32(m, hi), c2 = dxilConstI32(m, space), c3 = dxilConstI8(m, cls);
  if (c0 == DX_VAL_NONE || c1 == DX_VAL_NONE || c2 == DX_VAL_NONE || c3 == DX_VAL_NONE) return DX_VAL_NONE;
  uint64_t a0 = c0 & ~DX_VAL_CONST, a1 = c1 & ~DX_VAL_CONST, a2 = c2 & ~DX_VAL_CONST, a3 = c3 & ~DX_VAL_CONST;
  for (uint32_t i = 0; i < m->nconst; i++) {
    const DxConst *x = &m->consts[i];
    if (x->kind == CK_RESBIND && x->v0 == a0 && x->v1 == a1 && x->v2 == a2 && x->v3 == a3)
      return DX_VAL_CONST | i;
  }
  if (m->nconst == m->cap_const) {
    uint32_t nc = m->cap_const ? m->cap_const * 2u : 64u;
    DxConst *p = (DxConst *)realloc(m->consts, (size_t)nc * sizeof *p);
    if (!p) { m->oom = 1; return DX_VAL_NONE; }
    m->consts = p; m->cap_const = nc;
  }
  uint32_t id = m->nconst++;
  m->consts[id] = (DxConst){ .kind = CK_RESBIND, .ty = DX_TY_RESBIND, .v0 = a0, .v1 = a1, .v2 = a2, .v3 = a3, .val_id = UINT32_MAX };
  return DX_VAL_CONST | id;
}
void dxilEnableRootCb0(DxilMod *m, uint32_t size_bytes) {
  if (m) m->root_cb0_bytes = size_bytes ? size_bytes : 4096u;
}

uint32_t dxilAddBlock(DxilMod *m) {
  if (!m || m->oom) return 0u;
  if (m->nblk == m->cap_blk) {
    uint32_t nc = m->cap_blk ? m->cap_blk * 2u : 16u;
    DxBlock *p = (DxBlock *)realloc(m->blks, (size_t)nc * sizeof *p);
    if (!p) { m->oom = 1; return 0u; }
    m->blks = p; m->cap_blk = nc;
  }
  uint32_t id = m->nblk++;
  memset(&m->blks[id], 0, sizeof m->blks[id]);
  return id;
}
void     dxilSetBlock(DxilMod *m, uint32_t bb) { if (m) m->cur_bb = bb; }
uint32_t dxilCurBlock(const DxilMod *m)        { return m ? m->cur_bb : 0u; }

static uint32_t pushArgs(DxilMod *m, const uint32_t *a, uint32_t n) {
  if (!n) return 0u;
  if (m->nargs + n > m->cap_args) {
    uint32_t nc = m->cap_args ? m->cap_args * 2u : 256u;
    while (nc < m->nargs + n) nc *= 2u;
    uint32_t *p = (uint32_t *)realloc(m->args, (size_t)nc * sizeof *p);
    if (!p) { m->oom = 1; return 0u; }
    m->args = p; m->cap_args = nc;
  }
  uint32_t off = m->nargs;
  memcpy(m->args + off, a, (size_t)n * sizeof *a);
  m->nargs += n;
  return off;
}

static DxVal emitInst(DxilMod *m, DxInstKind kind, DxType ty, uint32_t op, uint32_t flags,
                      const uint32_t *args, uint32_t nargs) {
  if (!m || m->oom || m->cur_bb >= m->nblk) return DX_VAL_NONE;
  if (ty == DX_TY_HALF) m->sfi0 |= DX_SFI_NATIVE_16BIT;
  uint32_t aoff = pushArgs(m, args, nargs);
  if (m->oom) return DX_VAL_NONE;
  if (m->ninst == m->cap_inst) {
    uint32_t nc = m->cap_inst ? m->cap_inst * 2u : 256u;
    DxInst *p = (DxInst *)realloc(m->insts, (size_t)nc * sizeof *p);
    if (!p) { m->oom = 1; return DX_VAL_NONE; }
    m->insts = p; m->cap_inst = nc;
  }
  uint32_t iid = m->ninst++;
  m->insts[iid] = (DxInst){
    .kind = kind, .ty = ty, .bb = m->cur_bb, .op = op, .flags = flags,
    .arg_off = aoff, .nargs = nargs, .val_id = UINT32_MAX
  };
  DxBlock *bk = &m->blks[m->cur_bb];
  if (kind == IK_PHI) {
    if (bk->nphi == bk->cap_phi) {
      uint32_t nc = bk->cap_phi ? bk->cap_phi * 2u : 8u;
      uint32_t *p = (uint32_t *)realloc(bk->phis, (size_t)nc * sizeof *p);
      if (!p) { m->oom = 1; return DX_VAL_NONE; }
      bk->phis = p; bk->cap_phi = nc;
    }
    bk->phis[bk->nphi++] = iid;
  } else {
    if (bk->ninst == bk->cap_inst) {
      uint32_t nc = bk->cap_inst ? bk->cap_inst * 2u : 32u;
      uint32_t *p = (uint32_t *)realloc(bk->insts, (size_t)nc * sizeof *p);
      if (!p) { m->oom = 1; return DX_VAL_NONE; }
      bk->insts = p; bk->cap_inst = nc;
    }
    bk->insts[bk->ninst++] = iid;
  }
  return iid;
}

static inline DxType dxValTypeOf(const DxilMod *m, DxVal v) {
  if (v == DX_VAL_NONE) return DX_TY_VOID;
  if (v & DX_VAL_CONST) {
    uint32_t ci = v & ~DX_VAL_CONST;
    return ci < m->nconst ? m->consts[ci].ty : DX_TY_VOID;
  }
  return v < m->ninst ? m->insts[v].ty : DX_TY_VOID;
}
DxVal dxilBinop(DxilMod *m, DxType ty, uint32_t op, DxVal a, DxVal b, uint32_t flags) {
  uint32_t args[2] = {a, b};
  return emitInst(m, IK_BINOP, ty, op, flags, args, 2u);
}
DxVal dxilCast(DxilMod *m, DxType dst_ty, uint32_t cast_op, DxVal a) {
  if (m && (dst_ty == DX_TY_HALF || dxValTypeOf(m, a) == DX_TY_HALF)) m->sfi0 |= DX_SFI_NATIVE_16BIT;
  uint32_t args[1] = {a};
  return emitInst(m, IK_CAST, dst_ty, cast_op, 0u, args, 1u);
}
DxVal dxilCmp(DxilMod *m, uint32_t pred, DxVal a, DxVal b) {
  if (m && dxValTypeOf(m, a) == DX_TY_HALF) m->sfi0 |= DX_SFI_NATIVE_16BIT;
  uint32_t args[2] = {a, b};
  return emitInst(m, IK_CMP, DX_TY_I1, pred, 0u, args, 2u);
}
_Thread_local uint32_t g_dxil_diag_nsel;   // Count requested selects for diagnostics.
DxVal dxilSelect(DxilMod *m, DxType ty, DxVal cond, DxVal tv, DxVal fv) {
  uint32_t args[3] = {tv, fv, cond};
  g_dxil_diag_nsel++;
  return emitInst(m, IK_SELECT, ty, 0u, 0u, args, 3u);
}
DxVal dxilPhi(DxilMod *m, DxType ty) {
  return emitInst(m, IK_PHI, ty, 0u, 0u, NULL, 0u);
}
DxVal dxilAllocaI32(DxilMod *m) {
  return emitInst(m, IK_ALLOCA_I32, DX_TY_I32PTR, 0u, 0u, NULL, 0u);
}
DxVal dxilLoadI32(DxilMod *m, DxVal ptr) {
  uint32_t la[1] = {ptr};
  return emitInst(m, IK_LOAD_I32, DX_TY_I32, 0u, 0u, la, 1u);
}
void dxilStoreI32(DxilMod *m, DxVal ptr, DxVal val) {
  uint32_t sa[2] = {ptr, val};
  (void)emitInst(m, IK_STORE_I32, DX_TY_VOID, 0u, 0u, sa, 2u);
}
void dxilPhiAdd(DxilMod *m, DxVal phi, DxVal val, uint32_t pred_bb) {
  if (!m || m->oom || (phi & DX_VAL_CONST) || phi >= m->ninst) return;
  DxInst *in = &m->insts[phi];
  if (in->kind != IK_PHI) return;
  // Allocate new grown slice in args pool (simple & safe; PHIs are small)
  uint32_t old_n = in->nargs;
  uint32_t new_n = old_n + 2u;
  if (m->nargs + new_n > m->cap_args) {
    uint32_t nc = m->cap_args ? m->cap_args * 2u : 256u;
    while (nc < m->nargs + new_n) nc *= 2u;
    uint32_t *p = (uint32_t *)realloc(m->args, (size_t)nc * sizeof *p);
    if (!p) { m->oom = 1; return; }
    m->args = p; m->cap_args = nc;
  }
  uint32_t off = m->nargs;
  if (old_n) memcpy(m->args + off, m->args + in->arg_off, (size_t)old_n * sizeof(uint32_t));
  m->args[off + old_n] = val;
  m->args[off + old_n + 1u] = pred_bb;
  in->arg_off = off;
  in->nargs = new_n;
  m->nargs += new_n;
}
DxVal dxilExtract(DxilMod *m, DxType elem_ty, DxVal agg, uint32_t idx) {
  uint32_t args[1] = {agg};
  return emitInst(m, IK_EXTRACT, elem_ty, idx, 0u, args, 1u);
}
DxVal dxilExtractElem(DxilMod *m, DxType elem_ty, DxVal vec, DxVal idx) {
  uint32_t args[2] = {vec, idx};
  return emitInst(m, IK_EXTRACTELEMENT, elem_ty, 0u, 0u, args, 2u);
}
DxVal dxilCall(DxilMod *m, DxIntrinsic fn, const DxVal *args, uint32_t nargs) {
  if (!m || fn >= DX_FN_COUNT) return DX_VAL_NONE;
  m->fn_used[fn] = 1u;
  if (fn == DX_FN_RQ_ALLOC) m->sfi0 |= DX_SFI_RAYTRACING_1_1;
  if (fn >= DX_FN_WAVE_LANE_IDX && fn <= DX_FN_WAVE_READ_FIRST_I32) m->sfi0 |= DX_SFI_WAVE_OPS;
  if (fn == DX_FN_UNARY_F16 || fn == DX_FN_BINARY_F16 || fn == DX_FN_TERTIARY_F16) m->sfi0 |= DX_SFI_NATIVE_16BIT;
  return emitInst(m, IK_CALL, kFnSigs[fn].ret, (uint32_t)fn, 0u, args, nargs);
}
void dxilBr(DxilMod *m, uint32_t dst_bb) {
  (void)emitInst(m, IK_BR, DX_TY_VOID, dst_bb, 0u, NULL, 0u);
}
void dxilCondBr(DxilMod *m, DxVal cond, uint32_t true_bb, uint32_t false_bb) {
  uint32_t args[1] = {cond};
  (void)emitInst(m, IK_CONDBR, DX_TY_VOID, true_bb, false_bb, args, 1u);
}
void dxilRetVoid(DxilMod *m) {
  (void)emitInst(m, IK_RET, DX_TY_VOID, 0u, 0u, NULL, 0u);
}

int dxilSetRodata(DxilMod *m, const uint32_t *words, uint32_t nwords) {
  if (!m || !words || nwords == 0u) return -1;
  free(m->ro_words);
  m->ro_words = (uint32_t *)malloc((size_t)nwords * sizeof(uint32_t));
  if (!m->ro_words) { m->oom = 1; m->ro_nwords = 0u; return -1; }
  memcpy(m->ro_words, words, (size_t)nwords * sizeof(uint32_t));
  m->ro_nwords = nwords;
  return 0;
}
DxVal dxilRodataLoad(DxilMod *m, DxVal word_idx) {
  if (!m || m->ro_nwords == 0u) return dxilConstI32(m, 0u);
  DxVal c0 = dxilConstI32(m, 0u);
  uint32_t ga[2] = {c0, word_idx};
  DxVal ptr = emitInst(m, IK_GEP_RO, DX_TY_I8PTR, 0u, 0u, ga, 2u);
  uint32_t la[1] = {ptr};
  return emitInst(m, IK_LOAD_I32, DX_TY_I32, 0u, 0u, la, 1u);
}
int dxilSetLdsWords(DxilMod *m, uint32_t nwords) {
  if (!m || nwords == 0u) return -1;
  if (nwords > m->lds_nwords) m->lds_nwords = nwords;
  return 0;
}
DxVal dxilLdsLoad(DxilMod *m, DxVal word_idx) {
  if (!m || m->lds_nwords == 0u) return dxilConstI32(m, 0u);
  DxVal c0 = dxilConstI32(m, 0u);
  uint32_t ga[2] = {c0, word_idx};
  DxVal ptr = emitInst(m, IK_GEP_LDS, DX_TY_I8PTR, 0u, 0u, ga, 2u);
  uint32_t la[1] = {ptr};
  return emitInst(m, IK_LOAD_I32, DX_TY_I32, 0u, 0u, la, 1u);
}
void dxilLdsStore(DxilMod *m, DxVal word_idx, DxVal val) {
  if (!m || m->lds_nwords == 0u) return;
  DxVal c0 = dxilConstI32(m, 0u);
  uint32_t ga[2] = {c0, word_idx};
  DxVal ptr = emitInst(m, IK_GEP_LDS, DX_TY_I8PTR, 0u, 0u, ga, 2u);
  uint32_t sa[2] = {ptr, val};
  (void)emitInst(m, IK_STORE_I32, DX_TY_VOID, 0u, 0u, sa, 2u);
}
DxVal dxilLdsAtomic(DxilMod *m, uint32_t rmw_op, DxVal word_idx, DxVal val) {
  if (!m || m->lds_nwords == 0u) return dxilConstI32(m, 0u);
  DxVal c0 = dxilConstI32(m, 0u);
  uint32_t ga[2] = {c0, word_idx};
  DxVal ptr = emitInst(m, IK_GEP_LDS, DX_TY_I8PTR, 0u, 0u, ga, 2u);
  uint32_t aa[2] = {ptr, val};
  return emitInst(m, IK_ATOMICRMW, DX_TY_I32, rmw_op, 0u, aa, 2u);
}
DxVal dxilLdsCmpxchg(DxilMod *m, DxVal word_idx, DxVal cmp_val, DxVal new_val) {
  if (!m || m->lds_nwords == 0u) return dxilConstI32(m, 0u);
  DxVal c0 = dxilConstI32(m, 0u);
  uint32_t ga[2] = {c0, word_idx};
  DxVal ptr = emitInst(m, IK_GEP_LDS, DX_TY_I8PTR, 0u, 0u, ga, 2u);
  uint32_t ca[3] = {ptr, cmp_val, new_val};
  DxVal agg = emitInst(m, IK_CMPXCHG, DX_TY_CMPXCHG_I32, 0u, 0u, ca, 3u);
  return dxilExtract(m, DX_TY_I32, agg, 0u);
}

// Reuse identical pure instructions only within a block to avoid keeping values live across block boundaries.
// Pure = integer/float arithmetic, casts, compares, selects, aggregate extracts, address GEPs, loads of the
// immutable .rodata array, and the readnone / immutable-input dx.ops in lvnPureCall. Never memory the shader can
// write, samples, wave/cross-lane ops, atomics, barriers or anything with an effect. FP results are bit-identical
// (the same operation on the same bits), so this is exact under every FP mode.
static int lvnPureCall(uint32_t fn) {
  switch (fn) {
    case DX_FN_THREAD_ID: case DX_FN_GROUP_ID: case DX_FN_FLAT_TID_IN_GROUP:
    case DX_FN_CREATE_HANDLE_HEAP: case DX_FN_CREATE_HANDLE_BINDING: case DX_FN_ANNOTATE_HANDLE:
    case DX_FN_CB_LOAD_I32:   // constant buffers are immutable for the dispatch
    case DX_FN_UNARY_F32: case DX_FN_UNARY_F16: case DX_FN_UNARY_BITS_I32:
    case DX_FN_BINARY_F32: case DX_FN_BINARY_I32: case DX_FN_BINARY_F16:
    case DX_FN_TERTIARY_F32: case DX_FN_TERTIARY_I32: case DX_FN_TERTIARY_F16:
    case DX_FN_F32_TO_F16: case DX_FN_F16_TO_F32:
      return 1;
    default:
      return 0;
  }
}
static inline uint64_t lvnMix(uint64_t h, uint64_t v) { h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2); return h; }
static inline DxVal lvnFind(const uint32_t *rep, DxVal v) {
  while (!(v & DX_VAL_CONST) && v != DX_VAL_NONE && rep[v] != v) v = rep[v];
  return v;
}

void dxilSetCseFlags(DxilMod *m, uint32_t flags) {
  if (m) m->cse_flags = flags;
}

static inline int lvnIsConstU32(const DxilMod *m, DxVal v, uint32_t *out) {
  if (!(v & DX_VAL_CONST)) return 0;
  uint32_t ci = v & ~DX_VAL_CONST;
  if (ci >= m->nconst || m->consts[ci].kind != CK_INT || m->consts[ci].ty != DX_TY_I32) return 0;
  *out = (uint32_t)m->consts[ci].v0;
  return 1;
}
static inline int lvnIsConstIntVal(const DxilMod *m, DxVal v, uint64_t want) {
  if (!(v & DX_VAL_CONST)) return 0;
  uint32_t ci = v & ~DX_VAL_CONST;
  if (ci >= m->nconst || m->consts[ci].kind != CK_INT) return 0;
  return m->consts[ci].v0 == want;
}
static inline int lvnIsZeroFp(const DxilMod *m, DxType ty, DxVal v, int allow_neg_zero) {
  if (!(v & DX_VAL_CONST)) return 0;
  uint32_t ci = v & ~DX_VAL_CONST;
  if (ci >= m->nconst || m->consts[ci].kind != CK_FLOAT || m->consts[ci].ty != ty) return 0;
  if (ty == DX_TY_FLOAT) return m->consts[ci].v0 == 0ull || (allow_neg_zero && m->consts[ci].v0 == 0x80000000ull);
  if (ty == DX_TY_HALF)  return m->consts[ci].v0 == 0ull || (allow_neg_zero && m->consts[ci].v0 == 0x8000ull);
  return 0;
}
static inline int lvnIsOneFp(const DxilMod *m, DxType ty, DxVal v) {
  if (!(v & DX_VAL_CONST)) return 0;
  uint32_t ci = v & ~DX_VAL_CONST;
  if (ci >= m->nconst || m->consts[ci].kind != CK_FLOAT || m->consts[ci].ty != ty) return 0;
  if (ty == DX_TY_FLOAT) return m->consts[ci].v0 == 0x3f800000ull;
  if (ty == DX_TY_HALF)  return m->consts[ci].v0 == 0x3c00ull;
  return 0;
}
static DxVal lvnZeroInt(DxilMod *m, DxType ty) {
  switch (ty) {
    case DX_TY_I1:  return dxilConstI1(m, false);
    case DX_TY_I8:  return dxilConstI8(m, 0u);
    case DX_TY_I16: return dxilConstI16(m, 0u);
    case DX_TY_I32: return dxilConstI32(m, 0u);
    case DX_TY_I64: return dxilConstI64(m, 0ull);
    default: return DX_VAL_NONE;
  }
}
static int lvnKnownU16(const DxilMod *m, const uint32_t *rep, DxVal v) {
  v = lvnFind(rep, v);
  uint32_t c = 0u;
  if (lvnIsConstU32(m, v, &c)) return (c & 0xffff0000u) == 0u;
  if ((v & DX_VAL_CONST) || v >= m->ninst) return 0;
  const DxInst *di = &m->insts[v];
  if (di->ty != DX_TY_I32) return 0;
  if (di->kind == IK_CAST && di->op == DX_CAST_ZEXT && di->nargs == 1u) {
    DxType st = dxValTypeOf(m, lvnFind(rep, m->args[di->arg_off]));
    return st == DX_TY_I16 || st == DX_TY_I8 || st == DX_TY_I1;
  }
  if (di->kind == IK_BINOP && di->op == DX_BIN_AND && di->nargs == 2u) {
    DxVal x0 = lvnFind(rep, m->args[di->arg_off]), x1 = lvnFind(rep, m->args[di->arg_off + 1u]);
    if (lvnIsConstU32(m, x0, &c) && (c & 0xffff0000u) == 0u) return 1;
    if (lvnIsConstU32(m, x1, &c) && (c & 0xffff0000u) == 0u) return 1;
  }
  if (di->kind == IK_BINOP && di->op == DX_BIN_LSHR && di->nargs == 2u) {
    DxVal sh = lvnFind(rep, m->args[di->arg_off + 1u]);
    if (lvnIsConstU32(m, sh, &c) && c >= 16u && c < 32u) return 1;
  }
  return 0;
}
static int lvnMatchShl16(const DxilMod *m, const uint32_t *rep, DxVal v, DxVal *out_hi) {
  v = lvnFind(rep, v);
  if ((v & DX_VAL_CONST) || v >= m->ninst) return 0;
  const DxInst *di = &m->insts[v];
  if (di->kind != IK_BINOP || di->ty != DX_TY_I32 || di->op != DX_BIN_SHL || di->nargs != 2u) return 0;
  uint32_t c = 0u;
  if (!lvnIsConstU32(m, lvnFind(rep, m->args[di->arg_off + 1u]), &c) || c != 16u) return 0;
  *out_hi = lvnFind(rep, m->args[di->arg_off]);
  return 1;
}
static DxVal lvnTryFold(DxilMod *m, const uint32_t *rep, DxInst *in, uint32_t *a) {
  const uint32_t cf = m->cse_flags;
  if (!cf) return DX_VAL_NONE;
  if (cf & DXIL_CSE_PACK16) {
    if (in->kind == IK_BINOP && in->ty == DX_TY_I32 && in->nargs == 2u) {
      if (in->op == DX_BIN_AND) {
        uint32_t c = 0u;
        DxVal other = DX_VAL_NONE;
        if (lvnIsConstU32(m, a[1], &c) && c == 0xffffu) other = a[0];
        else if (lvnIsConstU32(m, a[0], &c) && c == 0xffffu) other = a[1];
        if (other != DX_VAL_NONE) {
          if (lvnKnownU16(m, rep, other)) return other;
          if (!(other & DX_VAL_CONST) && other < m->ninst) {
            const DxInst *oi = &m->insts[other];
            if (oi->kind == IK_BINOP && oi->ty == DX_TY_I32 && oi->op == DX_BIN_OR && oi->nargs == 2u) {
              DxVal o0 = lvnFind(rep, m->args[oi->arg_off]);
              DxVal o1 = lvnFind(rep, m->args[oi->arg_off + 1u]);
              DxVal hi = DX_VAL_NONE;
              if (lvnMatchShl16(m, rep, o0, &hi) && lvnKnownU16(m, rep, o1)) return o1;
              if (lvnMatchShl16(m, rep, o1, &hi) && lvnKnownU16(m, rep, o0)) return o0;
            }
          }
        }
      } else if (in->op == DX_BIN_LSHR) {
        uint32_t c = 0u;
        if (lvnIsConstU32(m, a[1], &c) && c == 16u) {
          DxVal hi = DX_VAL_NONE;
          if (lvnMatchShl16(m, rep, a[0], &hi) && lvnKnownU16(m, rep, hi)) return hi;
          if (!(a[0] & DX_VAL_CONST) && a[0] < m->ninst) {
            const DxInst *oi = &m->insts[a[0]];
            if (oi->kind == IK_BINOP && oi->ty == DX_TY_I32 && oi->op == DX_BIN_OR && oi->nargs == 2u) {
              DxVal o0 = lvnFind(rep, m->args[oi->arg_off]);
              DxVal o1 = lvnFind(rep, m->args[oi->arg_off + 1u]);
              if (lvnMatchShl16(m, rep, o0, &hi) && lvnKnownU16(m, rep, hi) && lvnKnownU16(m, rep, o1)) return hi;
              if (lvnMatchShl16(m, rep, o1, &hi) && lvnKnownU16(m, rep, hi) && lvnKnownU16(m, rep, o0)) return hi;
            }
          }
        }
      }
    } else if (in->kind == IK_CAST && in->op == DX_CAST_TRUNC && in->ty == DX_TY_I16 && in->nargs == 1u) {
      DxVal cur = a[0];
      for (int step = 0; step < 4 && !(cur & DX_VAL_CONST) && cur < m->ninst; step++) {
        const DxInst *di = &m->insts[cur];
        if (di->kind == IK_CAST && di->op == DX_CAST_ZEXT && di->nargs == 1u) {
          DxVal src = lvnFind(rep, m->args[di->arg_off]);
          if (dxValTypeOf(m, src) == DX_TY_I16) return src;
          break;
        }
        if (di->kind == IK_BINOP && di->ty == DX_TY_I32 && di->op == DX_BIN_AND && di->nargs == 2u) {
          uint32_t c = 0u;
          DxVal x0 = lvnFind(rep, m->args[di->arg_off]);
          DxVal x1 = lvnFind(rep, m->args[di->arg_off + 1u]);
          if (lvnIsConstU32(m, x1, &c) && c == 0xffffu) { cur = x0; continue; }
          if (lvnIsConstU32(m, x0, &c) && c == 0xffffu) { cur = x1; continue; }
        }
        if (di->kind == IK_BINOP && di->ty == DX_TY_I32 && di->op == DX_BIN_OR && di->nargs == 2u) {
          DxVal o0 = lvnFind(rep, m->args[di->arg_off]);
          DxVal o1 = lvnFind(rep, m->args[di->arg_off + 1u]);
          DxVal hi = DX_VAL_NONE;
          if (lvnMatchShl16(m, rep, o0, &hi)) { cur = o1; continue; }
          if (lvnMatchShl16(m, rep, o1, &hi)) { cur = o0; continue; }
        }
        break;
      }
      a[0] = cur;
    } else if (in->kind == IK_CAST && in->op == DX_CAST_BITCAST && in->nargs == 1u) {
      if (!(a[0] & DX_VAL_CONST) && a[0] < m->ninst) {
        const DxInst *di = &m->insts[a[0]];
        if (di->kind == IK_CAST && di->op == DX_CAST_BITCAST && di->nargs == 1u) {
          DxVal src = lvnFind(rep, m->args[di->arg_off]);
          if (dxValTypeOf(m, src) == in->ty) return src;
        }
      }
    }
  }
  if (cf & DXIL_CSE_FMF_FOLD) {
    if (in->kind == IK_BINOP && in->nargs == 2u) {
      if (in->ty == DX_TY_FLOAT || in->ty == DX_TY_HALF) {
        int nsz = (in->flags & DX_FMF_NO_SIGNED_ZEROS) != 0u;
        if (in->op == DX_BIN_ADD && nsz) {
          if (lvnIsZeroFp(m, in->ty, a[1], 1)) return a[0];
          if (lvnIsZeroFp(m, in->ty, a[0], 1)) return a[1];
        } else if (in->op == DX_BIN_SUB && nsz) {
          if (lvnIsZeroFp(m, in->ty, a[1], 1)) return a[0];
        } else if (in->op == DX_BIN_MUL) {
          if (lvnIsOneFp(m, in->ty, a[1])) return a[0];
          if (lvnIsOneFp(m, in->ty, a[0])) return a[1];
        } else if (in->op == DX_BIN_SDIV) {
          if (lvnIsOneFp(m, in->ty, a[1])) return a[0];
        }
      } else if (in->ty == DX_TY_I32 || in->ty == DX_TY_I64 || in->ty == DX_TY_I16 ||
                 in->ty == DX_TY_I8 || in->ty == DX_TY_I1) {
        if (in->op == DX_BIN_ADD) {
          if (lvnIsConstIntVal(m, a[1], 0ull)) return a[0];
          if (lvnIsConstIntVal(m, a[0], 0ull)) return a[1];
        } else if (in->op == DX_BIN_SUB) {
          if (lvnIsConstIntVal(m, a[1], 0ull)) return a[0];
          if (a[0] == a[1]) return lvnZeroInt(m, in->ty);
        } else if (in->op == DX_BIN_MUL) {
          if (lvnIsConstIntVal(m, a[1], 1ull)) return a[0];
          if (lvnIsConstIntVal(m, a[0], 1ull)) return a[1];
        } else if (in->op == DX_BIN_XOR) {
          if (a[0] == a[1]) return lvnZeroInt(m, in->ty);
          if (lvnIsConstIntVal(m, a[1], 0ull)) return a[0];
          if (lvnIsConstIntVal(m, a[0], 0ull)) return a[1];
        }
      }
    } else if (in->kind == IK_CALL && (in->op == DX_FN_UNARY_F32 || in->op == DX_FN_UNARY_F16) && in->nargs == 2u) {
      uint32_t dxop = 0u;
      if (lvnIsConstU32(m, a[0], &dxop) && (dxop == 6u /* FABS */ || dxop == 7u /* SATURATE */)) {
        if (!(a[1] & DX_VAL_CONST) && a[1] < m->ninst) {
          const DxInst *di = &m->insts[a[1]];
          uint32_t inner_op = 0u;
          if (di->kind == IK_CALL && di->op == in->op && di->nargs == 2u &&
              lvnIsConstU32(m, lvnFind(rep, m->args[di->arg_off]), &inner_op) && inner_op == dxop) {
            return a[1];
          }
        }
      }
    }
  }
  return DX_VAL_NONE;
}

int dxilLocalCse(DxilMod *m, uint32_t *out_removed) {
  if (out_removed) *out_removed = 0u;
  if (!m || m->oom) return -1;
  if (m->nblk == 0u || m->ninst == 0u) return 0;
  const uint32_t ni = m->ninst, nb = m->nblk;
  uint32_t removed = 0u, cap = 64u;
  while (cap < ni) cap <<= 1;
  uint32_t *rep = malloc((size_t)ni * sizeof *rep);
  uint32_t *bucket = malloc((size_t)cap * sizeof *bucket);
  struct LvnEnt { uint32_t id, next, slot; } *ent = malloc((size_t)ni * sizeof *ent);
  if (!rep || !bucket || !ent) { free(rep); free(bucket); free(ent); return -1; }
  for (uint32_t i = 0; i < ni; i++) rep[i] = i;
  for (uint32_t i = 0; i < cap; i++) bucket[i] = UINT32_MAX;
  for (uint32_t b = 0; b < nb; b++) {
    DxBlock *bk = &m->blks[b];
    uint32_t w = 0u, nent = 0u;
    for (uint32_t k = 0; k < bk->ninst; k++) {
      uint32_t id = bk->insts[k];
      DxInst *in = &m->insts[id];
      uint32_t *a = m->args + in->arg_off;
      uint32_t nv = (in->kind == IK_BR) ? 0u : (in->kind == IK_CONDBR) ? 1u : in->nargs;
      for (uint32_t j = 0; j < nv; j++) a[j] = lvnFind(rep, a[j]);
      int pure = 0;
      switch (in->kind) {
        case IK_BINOP: case IK_CAST: case IK_CMP: case IK_SELECT: case IK_EXTRACT: case IK_EXTRACTELEMENT:
        case IK_GEP_RO: case IK_GEP_LDS:
          pure = 1; break;
        case IK_CALL:
          pure = lvnPureCall(in->op); break;
        case IK_LOAD_I32:
          pure = in->nargs == 1u && !(a[0] & DX_VAL_CONST) && a[0] < ni && m->insts[a[0]].kind == IK_GEP_RO; break;
        default: break;
      }
      if (!pure || in->ty == DX_TY_VOID) { bk->insts[w++] = id; continue; }
      DxVal folded = lvnTryFold(m, rep, in, a);
      if (folded != DX_VAL_NONE) { rep[id] = folded; removed++; continue; }
      uint32_t a0 = in->nargs > 0u ? a[0] : 0u, a1 = in->nargs > 1u ? a[1] : 0u;
      int fp_comm = (m->cse_flags & DXIL_CSE_FMF_FOLD) &&
                    in->kind == IK_BINOP && (in->ty == DX_TY_FLOAT || in->ty == DX_TY_HALF) &&
                    (in->flags & DX_FMF_NO_SIGNED_ZEROS) &&
                    (in->op == DX_BIN_ADD || in->op == DX_BIN_MUL);
      int comm = in->nargs == 2u && a0 > a1 &&
                 (((in->kind == IK_BINOP && in->ty != DX_TY_FLOAT && in->ty != DX_TY_HALF &&
                    (in->op == DX_BIN_ADD || in->op == DX_BIN_MUL || in->op == DX_BIN_AND || in->op == DX_BIN_OR ||
                     in->op == DX_BIN_XOR)) || fp_comm) ||
                  (in->kind == IK_CMP && (in->op == DX_ICMP_EQ || in->op == DX_ICMP_NE)));
      if (comm) { a[0] = a1; a[1] = a0; }
      uint64_t h = lvnMix(lvnMix(lvnMix(lvnMix((uint64_t)in->kind, in->ty), in->op), in->flags), in->nargs);
      for (uint32_t j = 0; j < in->nargs; j++) h = lvnMix(h, a[j]);
      uint32_t slot = (uint32_t)(h ^ (h >> 29)) & (cap - 1u), hit = UINT32_MAX;
      for (uint32_t e = bucket[slot]; e != UINT32_MAX; e = ent[e].next) {
        const DxInst *oi = &m->insts[ent[e].id];
        if (oi->kind == in->kind && oi->ty == in->ty && oi->op == in->op && oi->flags == in->flags &&
            oi->nargs == in->nargs && !memcmp(m->args + oi->arg_off, a, (size_t)in->nargs * sizeof *a)) { hit = ent[e].id; break; }
      }
      if (hit != UINT32_MAX) { rep[id] = hit; removed++; continue; }
      ent[nent] = (struct LvnEnt){ id, bucket[slot], slot };
      bucket[slot] = nent++;
      bk->insts[w++] = id;
    }
    bk->ninst = w;
    while (nent) { nent--; bucket[ent[nent].slot] = UINT32_MAX; }   // block scope ends: clear the table
  }
  if (removed) {
    // Redirect every remaining use (later blocks, PHI incoming values, terminators) to the canonical value.
    for (uint32_t b = 0; b < nb; b++) {
      DxBlock *bk = &m->blks[b];
      for (uint32_t k = 0; k < bk->nphi; k++) {
        const DxInst *in = &m->insts[bk->phis[k]];
        for (uint32_t j = 0; j + 1u < in->nargs; j += 2u) m->args[in->arg_off + j] = lvnFind(rep, m->args[in->arg_off + j]);
      }
      for (uint32_t k = 0; k < bk->ninst; k++) {
        const DxInst *in = &m->insts[bk->insts[k]];
        uint32_t n = (in->kind == IK_BR) ? 0u : (in->kind == IK_CONDBR) ? 1u : in->nargs;
        for (uint32_t j = 0; j < n; j++) m->args[in->arg_off + j] = lvnFind(rep, m->args[in->arg_off + j]);
      }
    }
  }
  free(rep); free(bucket); free(ent);
  if (out_removed) *out_removed = removed;
  return 0;
}

// ---- numbers that carry two 16-bit halves (dxilSplitHalves) ----
// The console packs two half floats into one register. Where such a register is chosen between (select) or comes together from several places (phi), Apple's compiler keeps all 32 bits alive in a register
// of its own, beside the halves already unpacked from it. A select or phi of 32 bits whose every reader takes only the lower or only the upper 16 bits, or is such a select or phi itself, is made once
// for each half here. The same bits come out; the packed number is put together again behind it for the readers, whose unpacking the converter then folds away.
// Readers that count: a cut to 16 bits or fewer, a shift by 16 to 31, an "and" with a mask inside one half, legacyF16ToF32 (looks at the lower half only). Dead code does not count as a reader.
// Runs behind dxilLocalCse. Returns how many selects and phis were split; 0: the module is as it was.
static inline uint32_t halfArgs(const DxInst *in) { return in->kind == IK_BR ? 0u : in->kind == IK_CONDBR ? 1u : in->nargs; }
static int takesHalf(const DxilMod *m, const DxInst *in, uint32_t j) {   // does the reader look at one half of its argument j only?
  const uint32_t *a = m->args + in->arg_off; uint32_t c = 0u;
  if (in->kind == IK_CAST) return in->op == DX_CAST_TRUNC && (in->ty == DX_TY_I16 || in->ty == DX_TY_I8 || in->ty == DX_TY_I1);
  if (in->kind == IK_CALL) return in->op == DX_FN_F16_TO_F32 && j == 1u;
  if (in->kind != IK_BINOP || in->nargs != 2u) return 0;
  if (in->op == DX_BIN_AND) return lvnIsConstU32(m, a[j ^ 1u], &c) && (!(c >> 16) || !(c & 0xffffu));
  return (in->op == DX_BIN_LSHR || in->op == DX_BIN_ASHR || in->op == DX_BIN_SHL) && j == 0u && lvnIsConstU32(m, a[1], &c) && c >= 16u && c < 32u;
}
static DxVal halfOf(DxilMod *m, const uint32_t *half, uint32_t ni, DxVal v, uint32_t up) {   // the lower (up 0) or upper half of an argument: a constant's, or the number made for it
  if (!(v & DX_VAL_CONST)) return v < ni ? half[2u * v + up] : DX_VAL_NONE;
  const DxConst c = m->consts[v & ~DX_VAL_CONST];
  return c.kind == CK_UNDEF ? dxilConstUndef(m, DX_TY_I16) : dxilConstI16(m, (uint16_t)(c.v0 >> (16u * up)));
}
static uint32_t halfNew(DxilMod *m, uint32_t bb, DxInstKind kind, DxType ty, uint32_t op, const uint32_t *args, uint32_t n) {   // an instruction that no block holds yet
  m->cur_bb = bb; const uint32_t id = emitInst(m, kind, ty, op, 0u, args, n);
  if (id != DX_VAL_NONE && kind != IK_PHI) m->blks[bb].ninst--;
  return id;
}
int dxilSplitHalves(DxilMod *m) {
  if (!m || m->oom || !m->ninst) return 0;
  enum { LIVE = 1, SPLIT = 2, CUT = 4, OLD = 5 };   // OLD: at most so many new instructions follow one
  const uint32_t ni = m->ninst, nb = m->nblk, cur = m->cur_bb; int count = 0, ok = 0;
  uint8_t *is = calloc(ni, 1); uint32_t *todo = malloc((size_t)ni * sizeof *todo), *half = malloc((size_t)ni * 2u * sizeof *half), *more = malloc((size_t)ni * sizeof *more);
  if (!is || !todo || !half || !more) goto done;
  memset(half, 0xff, (size_t)ni * 2u * sizeof *half); memset(more, 0xff, (size_t)ni * sizeof *more);
  uint32_t top = 0;
  for (uint32_t b = 0; b < nb; b++) for (uint32_t k = 0; k < m->blks[b].ninst; k++) {
    const uint32_t id = m->blks[b].insts[k]; const DxInst *in = &m->insts[id];
    const int pure = in->kind <= IK_EXTRACTELEMENT || in->kind == IK_GEP_RO || in->kind == IK_GEP_LDS || (in->kind == IK_CALL && lvnPureCall(in->op));
    if (!pure) { is[id] |= LIVE; todo[top++] = id; }
  }
  while (top) {
    const DxInst *in = &m->insts[todo[--top]];
    for (uint32_t j = 0, n = halfArgs(in); j < n; j += in->kind == IK_PHI ? 2u : 1u) { const DxVal v = m->args[in->arg_off + j]; if (v < ni && !is[v]) { is[v] = LIVE; todo[top++] = v; } }
  }
  for (uint32_t i = 0; i < ni; i++) {
    const DxInst *in = &m->insts[i];
    if (!is[i] || in->ty != DX_TY_I32 || (in->kind != IK_PHI && in->kind != IK_SELECT)) continue;
    int fits = in->nargs != 0u;
    for (uint32_t j = 0, n = in->kind == IK_PHI ? in->nargs : 2u; j < n; j += in->kind == IK_PHI ? 2u : 1u) {
      const DxVal v = m->args[in->arg_off + j];
      if (v == DX_VAL_NONE || dxValTypeOf(m, v) != DX_TY_I32) fits = 0;
      else if (v & DX_VAL_CONST) { const DxConstKind c = m->consts[v & ~DX_VAL_CONST].kind; fits &= c == CK_INT || c == CK_UNDEF; }
    }
    if (fits) is[i] |= SPLIT;
  }
  for (int again = 1; again;) {   // until nothing changes: one reader that wants more keeps the whole chain behind it packed
    again = 0;
    for (uint32_t i = 0; i < ni; i++) {
      const DxInst *in = &m->insts[i];
      if (!(is[i] & LIVE) || (is[i] & SPLIT)) continue;
      for (uint32_t j = 0, n = halfArgs(in); j < n; j += in->kind == IK_PHI ? 2u : 1u) {
        const DxVal v = m->args[in->arg_off + j];
        if (v < ni && (is[v] & SPLIT) && !takesHalf(m, in, j)) { is[v] &= (uint8_t)~SPLIT; again = 1; }
      }
    }
  }
  for (uint32_t i = 0; i < ni; i++) if (is[i] & SPLIT) {
    const DxInst *in = &m->insts[i]; count++;
    for (uint32_t j = 0, n = in->kind == IK_PHI ? in->nargs : 2u; j < n; j += in->kind == IK_PHI ? 2u : 1u) { const DxVal v = m->args[in->arg_off + j]; if (v < ni && !(is[v] & SPLIT)) is[v] |= CUT; }
  }
  if (!count) { ok = 1; goto done; }
  for (uint32_t i = 0; i < ni; i++) {   // the numbers first, what they are made from after: a phi can read what stands behind it
    const DxInst in = m->insts[i];
    if (is[i] & SPLIT) {
      const DxVal none[3] = {i, i, i};
      for (uint32_t up = 0; up < 2u; up++) half[2u * i + up] = halfNew(m, in.bb, in.kind, DX_TY_I16, 0u, none, in.kind == IK_PHI ? 0u : 3u);
      const DxVal lo = halfNew(m, in.bb, IK_CAST, DX_TY_I32, DX_CAST_ZEXT, &half[2u * i], 1u), hi = halfNew(m, in.bb, IK_CAST, DX_TY_I32, DX_CAST_ZEXT, &half[2u * i + 1u], 1u);
      const DxVal s[2] = {hi, dxilConstI32(m, 16u)}, o[2] = {lo, halfNew(m, in.bb, IK_BINOP, DX_TY_I32, DX_BIN_SHL, s, 2u)};
      more[i] = halfNew(m, in.bb, IK_BINOP, DX_TY_I32, DX_BIN_OR, o, 2u);   // the packed number: the last of six
    } else if (is[i] & CUT) {
      const DxVal s[2] = {i, dxilConstI32(m, 16u)}; half[2u * i] = halfNew(m, in.bb, IK_CAST, DX_TY_I16, DX_CAST_TRUNC, s, 1u);
      const DxVal up = halfNew(m, in.bb, IK_BINOP, DX_TY_I32, DX_BIN_LSHR, s, 2u); more[i] = half[2u * i + 1u] = halfNew(m, in.bb, IK_CAST, DX_TY_I16, DX_CAST_TRUNC, &up, 1u);
    }
    if (m->oom) goto done;
  }
  for (uint32_t i = 0; i < ni; i++) if (is[i] & SPLIT) for (uint32_t up = 0; up < 2u; up++) {
    const DxInst in = m->insts[i]; const uint32_t id = half[2u * i + up];
    if (in.kind == IK_PHI) for (uint32_t j = 0; j + 1u < in.nargs; j += 2u) dxilPhiAdd(m, id, halfOf(m, half, ni, m->args[in.arg_off + j], up), m->args[in.arg_off + j + 1u]);
    else {
      const DxVal t = halfOf(m, half, ni, m->args[in.arg_off], up), f = halfOf(m, half, ni, m->args[in.arg_off + 1u], up); uint32_t *a = m->args + m->insts[id].arg_off;
      a[0] = t; a[1] = f; a[2] = m->args[in.arg_off + 2u];
    }
    if (m->oom) goto done;
  }
  for (uint32_t b = 0; b < nb; b++) {   // every block's list again: behind a number what was made from it, in the order it was made
    DxBlock *bk = &m->blks[b]; uint64_t n = 0; uint32_t w = 0, p = 0;
    for (uint32_t k = 0; k < bk->nphi; k++) if (bk->phis[k] < ni && more[bk->phis[k]] != UINT32_MAX) n += OLD;
    for (uint32_t k = 0; k < bk->ninst; k++) n += more[bk->insts[k]] != UINT32_MAX ? 1u + OLD + 1u : 1u;
    uint32_t *list = malloc((size_t)(n + 1u) * sizeof *list); if (!list) { m->oom = 1; goto done; }
    for (uint32_t k = 0; k < bk->nphi; k++) {
      const uint32_t id = bk->phis[k];
      if (id < ni && more[id] != UINT32_MAX) for (uint32_t j = is[id] & SPLIT ? more[id] - 3u : more[id] - 2u; j <= more[id]; j++) list[w++] = j;
      if (id >= ni || !(is[id] & SPLIT)) bk->phis[p++] = id;
    }
    bk->nphi = p;
    for (uint32_t k = 0; k < bk->ninst; k++) {
      const uint32_t id = bk->insts[k];
      if (!(is[id] & SPLIT)) list[w++] = id;
      if (more[id] != UINT32_MAX) for (uint32_t j = is[id] & SPLIT ? more[id] - 5u : more[id] - 2u; j <= more[id]; j++) list[w++] = j;
    }
    free(bk->insts); bk->insts = list; bk->ninst = w; bk->cap_inst = (uint32_t)n + 1u;
  }
  for (uint32_t i = 0; i < ni; i++) if (!(is[i] & SPLIT)) {   // the readers get the number put together again
    const DxInst *in = &m->insts[i];
    for (uint32_t j = 0, n = halfArgs(in); j < n; j += in->kind == IK_PHI ? 2u : 1u) { const DxVal v = m->args[in->arg_off + j]; if (v < ni && (is[v] & SPLIT)) m->args[in->arg_off + j] = more[v]; }
  }
  m->sfi0 |= DX_SFI_NATIVE_16BIT; ok = 1;
done:
  if (!ok) m->oom = 1;
  m->cur_bb = cur; free(is); free(todo); free(half); free(more);
  return ok ? count : -1;
}

static inline uint32_t resolveValId(const DxilMod *m, DxVal v) {
  if (v & DX_VAL_CONST) return m->consts[v & ~DX_VAL_CONST].val_id;
  return m->insts[v].val_id;
}

typedef struct {
  Bc      *bc;
  uint32_t count; // 0-based count of emitted metadata nodes; helpers return 1-based operand ref!
} MdEmit;
static uint64_t mdVal(MdEmit *me, uint32_t ty, uint32_t val_id) {
  uint64_t r[2] = {ty, val_id};
  bcRec(me->bc, 2u, r, 2u);
  return ++me->count;
}
static uint64_t mdStr(MdEmit *me, const char *s) {
  bcRecStr(me->bc, 1u, s);
  return ++me->count;
}
static uint64_t mdNode(MdEmit *me, const uint64_t *ops, uint32_t n) {
  bcRec(me->bc, 3u, ops, n);
  return ++me->count;
}
static uint64_t mdSigElem(MdEmit *me, const DxilMod *m, const DxSigElem *e, uint64_t m_one, uint64_t m_three) {
  uint64_t m_id   = mdVal(me, DX_TY_I32, resolveValId(m, dxilConstI32((DxilMod *)m, e->id)));
  uint64_t m_sem  = mdStr(me, e->sem);
  uint64_t m_cty  = mdVal(me, DX_TY_I8,  resolveValId(m, dxilConstI8((DxilMod *)m, e->comp_ty)));
  uint64_t m_sv   = mdVal(me, DX_TY_I8,  resolveValId(m, dxilConstI8((DxilMod *)m, e->sys_val)));
  uint64_t m_si0  = mdVal(me, DX_TY_I32, resolveValId(m, dxilConstI32((DxilMod *)m, e->sem_idx)));
  uint64_t m_sidx = mdNode(me, &m_si0, 1u);
  uint64_t m_intp = mdVal(me, DX_TY_I8,  resolveValId(m, dxilConstI8((DxilMod *)m, e->interp)));
  uint64_t m_cols = mdVal(me, DX_TY_I8,  resolveValId(m, dxilConstI8((DxilMod *)m, e->cols)));
  uint64_t m_srow = mdVal(me, DX_TY_I32, resolveValId(m, dxilConstI32((DxilMod *)m, (uint32_t)e->start_row)));
  uint64_t m_scol = mdVal(me, DX_TY_I8,  resolveValId(m, dxilConstI8((DxilMod *)m, (uint8_t)e->start_col)));
  uint64_t m_ext  = 0u;
  if (e->usage_mask) {
    uint64_t m_um = mdVal(me, DX_TY_I32, resolveValId(m, dxilConstI32((DxilMod *)m, e->usage_mask)));
    uint64_t eo[2] = {m_three, m_um};
    m_ext = mdNode(me, eo, 2u);
  }
  uint64_t ops[11] = {m_id, m_sem, m_cty, m_sv, m_sidx, m_intp, m_one, m_cols, m_srow, m_scol, m_ext};
  return mdNode(me, ops, 11u);
}

// Normalize a chain of guest group barriers with wave-uniform early
// returns. Require one site per phase and reject loops crossing a site.
// Retired waves skip all guest instructions but follow the same barriers
// as the surviving waves, with undef SSA operands on the retired edges.
static int dxGroupSync(const DxilMod *m, const DxInst *in) {
  if (in->kind != IK_CALL || in->op != DX_FN_BARRIER || in->nargs != 2) return 0;
  DxVal mode = m->args[in->arg_off+1];
  return (mode & DX_VAL_CONST) && (m->consts[mode & ~DX_VAL_CONST].v0 & 1u);
}

static int dxTrivialExit(const DxilMod *m, uint32_t b) {
  const DxBlock *bk = &m->blks[b];
  return bk->nphi == 0u && bk->ninst == 1u && m->insts[bk->insts[0]].kind == IK_RET;
}

// Each exchange starts in its own straight-line block. In an acyclic
// guest, redirect every edge bypassing it through that block, in order.
// The bypassing wave owns a disjoint scratch slice and ignores the result.
// No guest memory operation moves into the exchange or across a branch.
static unsigned dxBranchCount(const DxInst *t) {
  return t->kind == IK_BR ? 1 : t->kind == IK_CONDBR ? 2 : 0;
}

int dxilMeshGate(DxilMod *m, uint32_t gate, int loops) {
  enum { MAX_EDGES = 64 };
  typedef struct { uint32_t src, side, dst, in, out; } Edge;
  Edge edges[MAX_EDGES];
  uint32_t n = m->nblk, ni = m->ninst, count = 0, queued = 1;
  uint32_t *tmp = calloc(5ull*n + ni, sizeof *tmp);
  if (!tmp || m->oom || gate >= n || m->blks[gate].nphi) { free(tmp); return 0; }
  uint32_t *order = tmp, *rank = order+n, *degree = rank+n, *dom = degree+n, *left = dom+n, *map = left+n;
  int ok = 0;
  // A loop beside the gate: its way back does not count for the order. The gate itself must not be in one. again[b]: bit j, way j of block b goes back.
  uint8_t *again = calloc(3ull*n, 1), *state = again ? again + n : NULL, *side = again ? again + 2ull*n : NULL;
  uint32_t *stack = malloc((n + 1ull) * sizeof *stack);
  if (!again || !stack) goto done;
  for (uint32_t top = (stack[0] = 0, state[0] = 1, 1); top;) {
    const uint32_t b = stack[top-1];
    DxBlock *bb = &m->blks[b];
    const DxInst *t = bb->ninst ? &m->insts[bb->insts[bb->ninst-1]] : NULL;
    if (!t || side[b] >= dxBranchCount(t)) { state[b] = 2; top--; continue; }
    const unsigned j = side[b]++;
    const uint32_t dst = j ? t->flags : t->op;
    if (!dst || dst >= n) goto done;
    if (state[dst] == 1) { if (!loops) goto done; again[b] |= (uint8_t)(1u << j); }
    else if (!state[dst]) { state[dst] = 1; stack[top++] = dst; }
  }
  for (uint32_t b = 0; b < n; b++) {
    DxBlock *bb = &m->blks[b];
    if (!bb->ninst) goto done;
    const DxInst *t = &m->insts[bb->insts[bb->ninst-1]];
    if (!dxBranchCount(t) && t->kind != IK_RET) goto done;
    for (unsigned j = 0; j < dxBranchCount(t); j++) {
      uint32_t dst = j ? t->flags : t->op;
      if (!dst || dst >= n) goto done;
      if (again[b] >> j & 1) continue;
      degree[dst]++;
    }
    dom[b] = UINT32_MAX;
  }
  dom[0] = 0;
  for (uint32_t i = 0; i < queued; i++) {
    uint32_t b = order[i];
    rank[b] = i;
    DxBlock *bb = &m->blks[b];
    DxInst *t = &m->insts[bb->insts[bb->ninst-1]];
    for (unsigned j = 0; j < dxBranchCount(t); j++) {
      uint32_t dst = j ? t->flags : t->op;
      if (again[b] >> j & 1) continue;
      uint32_t x = b, y = dom[dst];
      if (y != UINT32_MAX) while (x != y) {
        if (rank[x] > rank[y]) x = dom[x]; else y = dom[y];
      }
      dom[dst] = x;
      if (!--degree[dst]) order[queued++] = dst;
    }
  }
  if (queued != n || degree[gate]) goto done;
  // The gate must have exactly one original entry and a single resume.
  DxBlock *gb = &m->blks[gate];
  uint32_t last = gb->insts[gb->ninst-1];
  if (m->insts[last].kind != IK_BR) goto done;
  uint32_t resume = m->insts[last].op;
  for (int more = 1; more;) {   // once, and again as long as a way back adds something
    more = 0;
    for (uint32_t i = n; i-- > 0;) {
      uint32_t b = order[i];
      DxBlock *bb = &m->blks[b];
      DxInst *t = &m->insts[bb->insts[bb->ninst-1]];
      for (unsigned j = 0; j < dxBranchCount(t); j++) {
        uint32_t dst = j ? t->flags : t->op;
        if ((dst == gate || left[dst]) && !left[b]) { left[b] = 1; if (again[b]) more = 1; }
      }
    }
  }
  if (left[gate]) goto done;
  unsigned active = UINT32_MAX;
  for (uint32_t b = 0; b < n; b++) if (left[b]) {
    DxBlock *bb = &m->blks[b];
    DxInst *t = &m->insts[bb->insts[bb->ninst-1]];
    for (unsigned j = 0; j < dxBranchCount(t); j++) {
      uint32_t dst = j ? t->flags : t->op;
      if (left[dst]) continue;
      if (count == MAX_EDGES) goto done;
      if (dst == gate) {
        if (active != UINT32_MAX) goto done;
        active = count;
      }
      edges[count++] = (Edge){b,j,dst,0,0};
    }
  }
  if (active == UINT32_MAX || !left[0]) goto done;
  if (count == 1) { ok = 1; goto done; }
  for (uint32_t j = 0; j < count; j++) {
    Edge *edge = &edges[j];
    edge->in = dxilAddBlock(m);
    edge->out = dxilAddBlock(m);
    if (m->oom) goto done;
    DxBlock *src = &m->blks[edge->src];
    DxInst *term = &m->insts[src->insts[src->ninst-1]];
    if (edge->side) term->flags = edge->in; else term->op = edge->in;
    dxilSetBlock(m, edge->in);
    dxilBr(m, gate);
    dxilSetBlock(m, edge->out);
    dxilBr(m, j == active ? resume : edge->dst);
    DxBlock *dst = &m->blks[j == active ? resume : edge->dst];
    for (uint32_t k = 0; k < dst->nphi; k++) {
      DxInst *ph = &m->insts[dst->phis[k]];
      for (uint32_t a = 1; a < ph->nargs; a+=2) {
        uint32_t *pred = &m->args[ph->arg_off+a];
        if (*pred == (j == active ? gate : edge->src)) *pred = edge->out;
      }
    }
  }
  dxilSetBlock(m, gate);
  DxVal route = dxilPhi(m, DX_TY_I32);
  for (uint32_t j = 0; j < count; j++)
    dxilPhiAdd(m, route, dxilConstI32(m, j), edges[j].in);
  // Re-establish SSA dominance at the new join. Forward a value on
  // exactly those incoming edges where it is in scope. Inactive exchange
  // operands get zero, including lane numbers, never a poison address.
  for (uint32_t i = 0; i < ni; i++) {
    DxInst u = m->insts[i];
    if (left[u.bb]) continue;
    for (uint32_t a = 0; a < u.nargs; a += u.kind == IK_PHI ? 2 : 1) {
      DxVal v = m->args[u.arg_off+a];
      if (v >= ni || !left[m->insts[v].bb] || !m->insts[v].bb) continue;
      if (!map[v]) {
        DxInst def = m->insts[v];
        uint64_t missing = 0;
        for (uint32_t j = 0; j < count; j++) {
          unsigned x = edges[j].src;
          while (rank[x] > rank[def.bb]) x = dom[x];
          if (x != def.bb) missing |= 1ull << j;
        }
        DxVal val = v;
        if (missing) {
          DxVal zero;
          switch (def.ty) {
            case DX_TY_I32: zero = dxilConstI32(m, 0); break;
            case DX_TY_I16: zero = dxilConstI16(m, 0); break;
            case DX_TY_I1: zero = dxilConstI1(m, 0); break;
            case DX_TY_HALF: zero = dxilConstF16Bits(m, 0u); break;
            case DX_TY_FLOAT: zero = dxilConstF32(m, 0); break;
            case DX_TY_I64: zero = dxilConstI64(m, 0); break;
            default: goto done;
          }
          val = dxilPhi(m, def.ty);
          for (uint32_t j = 0; j < count; j++)
            dxilPhiAdd(m, val, (missing >> j) & 1 ? zero : v, edges[j].in);
          if (m->oom) goto done;
        }
        map[v] = val+1;
      }
      m->args[u.arg_off+a] = map[v]-1;
    }
  }
  m->blks[gate].ninst--;
  for (uint32_t j = 0; j+1 < count; j++) {
    uint32_t next = dxilAddBlock(m);
    dxilCondBr(m, dxilCmp(m, DX_ICMP_EQ, route, dxilConstI32(m, j)), edges[j].out, next);
    dxilSetBlock(m, next);
  }
  dxilBr(m, edges[count-1].out);
  ok = !m->oom;
done:
  free(tmp); free(again); free(stack);
  return ok;
}

uint32_t dxilLdsWords(const DxilMod *m) { return m ? m->lds_nwords : 0u; }
uint32_t dxilInstCount(const DxilMod *m) { return m ? m->ninst : 0u; }

// A barrier of the group that also puts its memory in order (a barrier for buffers alone does not).
static int dxGroupMemSync(const DxilMod *m, const DxInst *in) {
  return dxGroupSync(m, in) && (m->consts[m->args[in->arg_off + 1] & ~DX_VAL_CONST].v0 & 8u);
}

// The barrier behind the reads of a question (DxAsk) only keeps the next writer of the same two words away. Questions that can follow one another without another barrier of the group between them get
// words of their own here; then the next question's own barrier does that work, and the one behind the reads goes. Whatever the program itself does before and after a question still has the first barrier
// between it. A question that can follow itself, or finds all pairs of words taken, keeps its second barrier. Other questions and the program's own barriers are only looked at.
// Returns how many pairs of words are in use, 0: nothing was changed. kept: questions that still meet twice.
int dxilAskOnce(DxilMod *m, const DxAsk *ask, uint32_t n, uint32_t base, uint32_t *kept) {
  enum { PAIRS = 4 };
  if (kept) *kept = n;
  if (!m || m->oom || !n || !m->nblk || base + 2u * PAIRS > 8192u) return 0;
  uint32_t *who = malloc((m->ninst + 1ull) * sizeof *who), *todo = malloc((m->nblk + 1ull) * sizeof *todo);
  uint8_t *seen = malloc(m->nblk + 1ull), *next = calloc((size_t)n * n, 1), *pair = malloc(n), *twice = calloc(n, 1);
  int used = 0;
  if (!who || !todo || !seen || !next || !pair || !twice) goto done;
  for (uint32_t i = 0; i <= m->ninst; i++) who[i] = UINT32_MAX;
  for (uint32_t k = 0; k < n; k++) {
    const DxAsk *q = &ask[k];
    if (q->meet >= m->ninst || q->again >= m->ninst || q->at >= m->ninst || q->lo >= m->ninst || q->hi >= m->ninst || !dxGroupMemSync(m, &m->insts[q->meet]) || !dxGroupMemSync(m, &m->insts[q->again]) ||
        m->insts[q->meet].bb != m->insts[q->again].bb || m->insts[q->at].kind != IK_BINOP || m->insts[q->lo].kind != IK_LOAD_I32 || m->insts[q->hi].kind != IK_LOAD_I32) goto done;
    who[q->meet] = k;
  }
  // next[a][b]: b's barrier can be the first one of the group behind a's reads
  for (uint32_t k = 0; k < n; k++) {
    memset(seen, 0, m->nblk);
    uint32_t top = 0, b = m->insts[ask[k].again].bb, from = 0;
    while (from < m->blks[b].ninst && m->blks[b].insts[from] != ask[k].again) from++;
    for (from++;; from = 0) {
      const DxBlock *bk = &m->blks[b];
      uint32_t i = from;
      while (i < bk->ninst && !dxGroupMemSync(m, &m->insts[bk->insts[i]])) i++;
      if (i < bk->ninst) { if (who[bk->insts[i]] != UINT32_MAX) next[(size_t)k * n + who[bk->insts[i]]] = 1; }
      else if (bk->ninst) {
        const DxInst *t = &m->insts[bk->insts[bk->ninst - 1u]];
        for (unsigned j = 0; j < dxBranchCount(t); j++) {
          const uint32_t d = j ? t->flags : t->op;
          if (d >= m->nblk) goto done;
          if (!seen[d]) { seen[d] = 1; todo[top++] = d; }
        }
      }
      if (!top) break;
      b = todo[--top];
    }
  }
  for (uint32_t k = 0; k < n; k++) {
    if (next[(size_t)k * n + k]) { twice[k] = 1; memset(next + (size_t)k * n, 0, n); }
    unsigned taken = 0;
    for (uint32_t j = 0; j < k; j++) if (next[(size_t)k * n + j] || next[(size_t)j * n + k]) taken |= 1u << pair[j];
    uint8_t c = 0;
    while (c < PAIRS && taken >> c & 1u) c++;
    if (c == PAIRS) {   // meets twice: then nothing follows it without a barrier; those before it still can, and give way in the same manner
      twice[k] = 1; memset(next + (size_t)k * n, 0, n); c = 0;
      for (uint32_t j = 0; j < k; j++) if (next[(size_t)j * n + k] && pair[j] == c) { twice[j] = 1; memset(next + (size_t)j * n, 0, n); }
    }
    pair[k] = c;
    if (c + 1 > used) used = c + 1;
  }
  for (uint32_t a = 0; a < n; a++) for (uint32_t b = 0; b < n; b++) if (next[(size_t)a * n + b] && pair[a] == pair[b]) { used = 0; goto done; }   // must not happen; looked at before anything is changed
  if (dxilSetLdsWords(m, base + 2u * (uint32_t)used)) { used = 0; goto done; }
  uint32_t left = 0;
  for (uint32_t k = 0; k < n; k++) {
    const DxAsk *q = &ask[k];
    const uint32_t w = base + 2u * pair[k], lo = m->insts[m->args[m->insts[q->lo].arg_off]].arg_off + 1u, hi = m->insts[m->args[m->insts[q->hi].arg_off]].arg_off + 1u;
    m->args[m->insts[q->at].arg_off + 1u] = dxilConstI32(m, w);
    m->args[lo] = dxilConstI32(m, w);
    m->args[hi] = dxilConstI32(m, w + 1u);
    if (twice[k]) { left++; continue; }
    DxBlock *bk = &m->blks[m->insts[q->again].bb];
    uint32_t i = 0;
    while (i < bk->ninst && bk->insts[i] != q->again) i++;
    if (i == bk->ninst) continue;
    memmove(bk->insts + i, bk->insts + i + 1u, (bk->ninst - i - 1u) * sizeof *bk->insts);
    bk->ninst--;
  }
  if (kept) *kept = left;
done:
  free(who); free(todo); free(seen); free(next); free(pair); free(twice);
  return used;
}

int dxilConvergeRetiredWaves(DxilMod *m) {
  if (!m || m->oom || !m->nblk) return 0;
  enum { LIMIT = 64 };
  uint32_t sites[LIMIT], original = m->nblk, stage_count = 0, first = LIMIT;
  uint32_t *stage = malloc((original * 2ull + m->ninst) * sizeof *stage);
  if (!stage) return 0;
  uint32_t *queue = stage + original, *phase = queue + original;
  int ok = 0;
  for (unsigned i = 0; i < LIMIT; ++i) sites[i] = UINT32_MAX;
  for (uint32_t i = 0; i < original; ++i) stage[i] = UINT32_MAX;
  stage[0] = 0;
  queue[0] = 0;
  uint32_t n = 1, ni = m->ninst;
  while (n) {
    uint32_t b = queue[--n], k = stage[b];
    DxBlock *bk = &m->blks[b];
    if (!bk->ninst) goto done;
    for (uint32_t i = 0; i < bk->nphi; ++i) phase[bk->phis[i]] = k;
    for (uint32_t i = 0; i < bk->ninst; ++i) {
      uint32_t id = bk->insts[i];
      phase[id] = k;
      if (!dxGroupSync(m, &m->insts[id])) continue;
      if (k >= LIMIT || sites[k] != UINT32_MAX) goto done;
      sites[k++] = id;
      if (k > stage_count) stage_count = k;
    }
    DxInst *t = &m->insts[bk->insts[bk->ninst-1]];
    if (t->kind == IK_RET && k < first) first = k;
    unsigned edges = t->kind == IK_BR ? 1 : t->kind == IK_CONDBR ? 2 : 0;
    for (unsigned a = 0; a < edges; ++a) {
      uint32_t d = a ? t->flags : t->op;
      if (d >= original) goto done;
      if (dxTrivialExit(m, d)) {
        if (k < first) first = k;
        continue;
      }
      if (stage[d] == UINT32_MAX) { stage[d] = k; queue[n++] = d; }
      else if (stage[d] != k) goto done;
    }
  }
  if (first >= stage_count) { ok = 1; goto done; }
  uint32_t pads[LIMIT+1];
  for (uint32_t k = first; k <= stage_count; ++k) pads[k] = dxilAddBlock(m);
  if (m->oom) goto done;
  dxilSetBlock(m, pads[stage_count]);
  dxilRetVoid(m);
  for (uint32_t b = 0; b < original; ++b) {
    DxBlock *bk = &m->blks[b];
    if (stage[b] == UINT32_MAX) {
      if (!dxTrivialExit(m, b)) goto done;
      phase[bk->insts[0]] = stage_count;
      continue;
    }
    uint32_t id = bk->insts[bk->ninst-1], k = phase[id];
    if (k >= stage_count) continue;
    DxInst *t = &m->insts[id];
    if (t->kind == IK_RET) { t->kind = IK_BR; t->op = pads[k]; }
    else {
      if (dxTrivialExit(m, t->op)) t->op = pads[k];
      if (t->kind == IK_CONDBR && dxTrivialExit(m, t->flags)) t->flags = pads[k];
    }
  }
  for (uint32_t k = first; k < stage_count; ++k) {
    uint32_t sync = sites[k];
    if (sync >= ni || m->oom) goto done;
    uint32_t b = m->insts[sync].bb;
    uint32_t gate = dxilAddBlock(m), resume = dxilAddBlock(m);
    if (m->oom) goto done;
    DxBlock *src = &m->blks[b], *dst = &m->blks[resume];
    uint32_t cut = 0;
    while (cut < src->ninst && src->insts[cut] != sync) ++cut;
    if (cut + 1 >= src->ninst) goto done;
    dst->cap_inst = dst->ninst = src->ninst-cut-1;
    dst->insts = malloc(dst->ninst * sizeof *dst->insts);
    if (!dst->insts) goto done;
    memcpy(dst->insts, src->insts + cut + 1u, dst->ninst * sizeof *dst->insts);
    for (uint32_t i = 0; i < dst->ninst; ++i) m->insts[dst->insts[i]].bb = resume;
    src->ninst = cut;
    for (uint32_t i = 0; i < ni; ++i) {
      DxInst *in = &m->insts[i];
      if (in->kind != IK_PHI) continue;
      for (uint32_t j = 1; j < in->nargs; j += 2) {
        uint32_t *p = &m->args[in->arg_off+j];
        if (*p == b) *p = resume;
      }
    }
    dxilSetBlock(m, b);
    dxilBr(m, gate);
    dxilSetBlock(m, pads[k]);
    dxilBr(m, gate);
    dxilSetBlock(m, gate);
    DxVal active = dxilPhi(m, DX_TY_I1);
    dxilPhiAdd(m, active, dxilConstI1(m, true), b);
    dxilPhiAdd(m, active, dxilConstI1(m, false), pads[k]);
    for (uint32_t i = 0; i < ni; ++i) {
      if (phase[i] <= k) continue;
      DxInst u = m->insts[i];
      for (uint32_t j = 0; j < u.nargs; j += u.kind == IK_PHI ? 2u : 1u) {
        DxVal v = m->args[u.arg_off+j];
        if (v >= ni || phase[v] > k || !m->insts[v].bb) continue;
        DxType ty = m->insts[v].ty;
        if (ty != DX_TY_I32 && ty != DX_TY_I16 && ty != DX_TY_I1 && ty != DX_TY_I64 && ty != DX_TY_FLOAT && ty != DX_TY_HALF) goto done;
        DxVal f = dxilPhi(m, ty);
        dxilPhiAdd(m, f, v, b);
        dxilPhiAdd(m, f, dxilConstUndef(m, ty), pads[k]);
        if (m->oom) goto done;
        m->args[u.arg_off+j] = f;
      }
    }
    DxInst call = m->insts[sync];
    DxVal args[] = {m->args[call.arg_off],m->args[call.arg_off+1]};
    dxilCall(m, DX_FN_BARRIER, args, 2);
    dxilCondBr(m, active, resume, pads[k+1]);
  }
  ok = !m->oom;
done:
  free(stage);
  return ok;
}

// The console's barrier waits for the waves of a group that still run: a wave that has ended counts as arrived. A Metal or DXIL barrier waits for
// every wave, so an ended wave has to keep arriving until all have ended. dxilConvergeRetiredWaves does that when the barriers follow one another
// in a fixed order; here a barrier may stand in a loop that every wave leaves at a time of its own.
// Two words of group memory at `base` count the waves that have ended, in turns: phase j is the stretch between the group's barrier j and j+1, and a
// wave that ends in phase j adds one to word j&1. In phase j+1 only the other word changes, so everybody who reads word j&1 then reads the same
// number, and the other word was read the same way a phase earlier (or before the wave's own end, when it could not change either). The sum is the
// number of waves that ended up to phase j, the same for every ended wave: at `waves` nobody is left, and all of them leave after the same barrier.
// One barrier a turn; a living wave pays an xor on a register for it.
// Needs: all lanes of a SIMD group take every branch together (checked by the caller), 32 lanes a SIMD group, all of them started. `start` is the
// block whose plain branch leads into the program. Changes nothing when it returns 0 without having added a block.
uint32_t dxilBlocks(const DxilMod *m) { return m ? m->nblk : 0u; }
int dxilCountRetiredWaves(DxilMod *m, uint32_t start, uint32_t waves, uint32_t base) {
  if (!m || m->oom || start >= m->nblk || !waves || !m->blks[start].ninst || base + 2u > 8192u) return 0;
  const uint32_t original = m->nblk;
  DxInst *in = &m->insts[m->blks[start].insts[m->blks[start].ninst-1]];
  if (in->kind != IK_BR) return 0;
  const uint32_t first = in->op;
  uint32_t *preds = calloc(original * 5ull, sizeof *preds);   // edges into a block; one block they come from; odd: an odd number of barriers in it; then the values
  if (!preds) return 0;
  uint32_t *from = preds + original, *odd = from + original, nsync = 0, nret = 0;
  DxVal *in_v = (DxVal *)(odd + original), *out_v = in_v + original;
  int ok = 0;
  for (uint32_t b = 0; b < original; ++b) {
    DxBlock *bk = &m->blks[b];
    if (!bk->ninst) goto done;
    for (uint32_t i = 0; i < bk->ninst; ++i) if (dxGroupSync(m, &m->insts[bk->insts[i]])) { ++nsync; odd[b] ^= 1u; if (b == start) goto done; }
    const DxInst *t = &m->insts[bk->insts[bk->ninst-1]];
    if (t->kind == IK_RET) ++nret;
    else if (!dxBranchCount(t)) goto done;
    for (unsigned a = 0; a < dxBranchCount(t); ++a) {
      const uint32_t d = a ? t->flags : t->op;
      if (d >= original || d == start) goto done;
      preds[d]++; from[d] = b;
    }
  }
  if (!nsync || !nret || dxilSetLdsWords(m, base + 2u)) goto done;
  dxilAddSfi0(m, DX_SFI_WAVE_OPS);
  const DxVal zero = dxilConstI32(m, 0u), one = dxilConstI32(m, 1u), at = dxilConstI32(m, base);
  const DxVal sync[] = {dxilConstI32(m, 80u), dxilConstI32(m, 9u)};   // barrier: the group meets, group memory is seen
  const uint32_t init = dxilAddBlock(m), retire = dxilAddBlock(m), count = dxilAddBlock(m), wait = dxilAddBlock(m), turn = dxilAddBlock(m), end = dxilAddBlock(m);
  if (m->oom) goto done;
  // The guest's barriers show group memory too: the counts need it.
  for (uint32_t id = 0, n = m->ninst; id < n; ++id) if (dxGroupSync(m, &m->insts[id])) {
    uint32_t *mode = &m->args[m->insts[id].arg_off+1];
    const DxVal with = dxilConstI32(m, m->consts[*mode & ~DX_VAL_CONST].v0 | 8u);
    m->args[m->insts[id].arg_off+1] = with;
  }
  // Before the program: both words are 0 for everybody.
  dxilSetBlock(m, init);
  dxilLdsStore(m, at, zero);
  dxilLdsStore(m, dxilConstI32(m, base + 1u), zero);
  dxilCall(m, DX_FN_BARRIER, sync, 2);
  dxilBr(m, first);
  if (m->oom) goto done;
  m->insts[m->blks[start].insts[m->blks[start].ninst-1]].op = init;
  for (uint32_t i = 0; i < m->blks[first].nphi; ++i) {
    in = &m->insts[m->blks[first].phis[i]];
    for (uint32_t j = 1; j < in->nargs; j += 2) if (m->args[in->arg_off+j] == start) m->args[in->arg_off+j] = init;
  }
  // The phase's parity in every block: a PHI where ways meet, the way's own value elsewhere, turned over at the end of a block with an odd number of barriers.
  for (uint32_t b = 0; b < original; ++b) {
    in_v[b] = out_v[b] = DX_VAL_NONE;
    if (b == first && preds[b] == 1u) in_v[b] = zero;
    else if (preds[b] > 1u) { dxilSetBlock(m, b); in_v[b] = dxilPhi(m, DX_TY_I32); }
  }
  for (int more = 1; more && !m->oom;) {
    more = 0;
    for (uint32_t b = 0; b < original; ++b) {
      if (out_v[b] != DX_VAL_NONE) continue;
      if (in_v[b] == DX_VAL_NONE && preds[b] == 1u) in_v[b] = out_v[from[b]];
      if (in_v[b] == DX_VAL_NONE) continue;
      more = 1; out_v[b] = in_v[b];
      if (!odd[b]) continue;
      dxilSetBlock(m, b);
      out_v[b] = dxilBinop(m, DX_TY_I32, DX_BIN_XOR, in_v[b], one, 0);
      if (m->oom) goto done;
      DxBlock *bk = &m->blks[b];   // in front of the block's last instruction, its branch
      uint32_t x = bk->insts[bk->ninst-1]; bk->insts[bk->ninst-1] = bk->insts[bk->ninst-2]; bk->insts[bk->ninst-2] = x;
    }
  }
  dxilSetBlock(m, retire);
  const DxVal p0 = dxilPhi(m, DX_TY_I32);
  for (uint32_t b = 0; b < original && !m->oom; ++b) {
    const uint32_t tid = m->blks[b].insts[m->blks[b].ninst-1];
    if (b == start) { if (preds[first] > 1u) dxilPhiAdd(m, in_v[first], zero, init); continue; }
    if (out_v[b] == DX_VAL_NONE) out_v[b] = zero;   // nobody comes here, but a PHI wants a value for every way
    if (m->insts[tid].kind == IK_RET) { m->insts[tid].kind = IK_BR; m->insts[tid].op = retire; dxilPhiAdd(m, p0, out_v[b], b); continue; }
    for (unsigned a = 0; a < dxBranchCount(&m->insts[tid]); ++a) {
      const uint32_t d = a ? m->insts[tid].flags : m->insts[tid].op;
      if (preds[d] > 1u) dxilPhiAdd(m, in_v[d], out_v[b], b);
    }
  }
  const DxVal seen0 = dxilLdsLoad(m, dxilBinop(m, DX_TY_I32, DX_BIN_ADD, at, dxilBinop(m, DX_TY_I32, DX_BIN_XOR, p0, one, 0), 0));
  const DxVal lane[] = {dxilConstI32(m, 111u)};   // waveGetLaneIndex
  dxilCondBr(m, dxilCmp(m, DX_ICMP_EQ, dxilCall(m, DX_FN_WAVE_LANE_IDX, lane, 1), zero), count, wait);
  dxilSetBlock(m, count);
  (void)dxilLdsAtomic(m, DX_RMW_ADD, dxilBinop(m, DX_TY_I32, DX_BIN_ADD, at, p0, 0), one);
  dxilBr(m, wait);
  dxilSetBlock(m, wait);
  const DxVal p = dxilPhi(m, DX_TY_I32), seen = dxilPhi(m, DX_TY_I32);
  dxilCall(m, DX_FN_BARRIER, sync, 2);
  const DxVal now = dxilLdsLoad(m, dxilBinop(m, DX_TY_I32, DX_BIN_ADD, at, p, 0));
  dxilCondBr(m, dxilCmp(m, DX_ICMP_EQ, dxilBinop(m, DX_TY_I32, DX_BIN_ADD, seen, now, 0), dxilConstI32(m, waves)), end, turn);
  dxilSetBlock(m, turn);
  const DxVal flip = dxilBinop(m, DX_TY_I32, DX_BIN_XOR, p, one, 0);
  dxilBr(m, wait);
  dxilPhiAdd(m, p, p0, retire); dxilPhiAdd(m, p, p0, count); dxilPhiAdd(m, p, flip, turn);
  dxilPhiAdd(m, seen, seen0, retire); dxilPhiAdd(m, seen, seen0, count); dxilPhiAdd(m, seen, now, turn);
  dxilSetBlock(m, end);
  dxilRetVoid(m);
  ok = !m->oom;
done:
  free(preds);
  return ok;
}

// Inspect what will actually reach the converter, including scratch and
// synchronization introduced by the wave lowering and the loop passes.
unsigned dxilGroupUses(const DxilMod *m) {
  unsigned uses = m->lds_nwords ? DX_GROUP_SHARED : 0;
  for (uint32_t b = 0; b < m->nblk; b++) {
    const DxBlock *bb = &m->blks[b];
    for (uint32_t k = 0; k < bb->ninst; k++) {
      const DxInst *in = &m->insts[bb->insts[k]];
      if (in->kind != IK_CALL) continue;
      const DxVal *a = m->args + in->arg_off;
      uint32_t op;
      switch (in->op) {
        case DX_FN_BARRIER:
          // Mode 2 is a device fence with no group wait.
          if (in->nargs != 2 || !lvnIsConstU32(m, a[1], &op) || op != 2) uses |= DX_GROUP_SHARED;
          break;
        case DX_FN_QUAD_READ_LANE_I32: case DX_FN_QUAD_OP_I32:
        case DX_FN_SAMPLE_F32: case DX_FN_SAMPLE_BIAS_F32: case DX_FN_SAMPLE_CMP_F32: case DX_FN_CALC_LOD:
          uses |= DX_GROUP_QUAD;
          break;
        case DX_FN_UNARY_F32: case DX_FN_UNARY_F16:
          if (!lvnIsConstU32(m, a[0], &op) || (op >= 83 && op <= 86)) uses |= DX_GROUP_QUAD;
          break;
        case DX_FN_THREAD_ID: uses |= DX_GROUP_UNKNOWN; break;
      }
    }
  }
  return uses;
}

// Run after the last optimization. Keep the original result numbers so
// every consumer, including the group list and TG_SIZE, stays untouched.
int dxilWideGroups(DxilMod *m, unsigned width) {
  if (m->oom || m->stage != DX_STAGE_CS || m->gy != 1 || m->gz != 1) return 0;
  for (uint32_t b = 0; b < m->nblk; b++) {
    DxBlock *bb = &m->blks[b];
    for (uint32_t k = 0; k < bb->ninst; k++) {
      const uint32_t id = bb->insts[k];
      const DxInst old = m->insts[id];
      if (old.kind != IK_CALL || (old.op != DX_FN_GROUP_ID && old.op != DX_FN_FLAT_TID_IN_GROUP)) continue;
      const int place = old.op == DX_FN_FLAT_TID_IN_GROUP;
      uint32_t axis = 0;
      if (!place && (!lvnIsConstU32(m, m->args[old.arg_off + 1], &axis) || axis > 2)) return 0;
      const DxVal a[] = {dxilConstI32(m, 93), dxilConstI32(m, axis)};  // dx.op.threadId
      if (axis) {
        m->insts[id].op = DX_FN_THREAD_ID;
        m->args[old.arg_off] = a[0];
        m->fn_used[DX_FN_THREAD_ID] = 1;
        continue;
      }
      dxilSetBlock(m, b);
      const DxVal x = dxilCall(m, DX_FN_THREAD_ID, a, 2);
      const DxVal args[] = {x, dxilConstI32(m, m->gx)};
      const uint32_t off = pushArgs(m, args, 2);
      if (m->oom || x == DX_VAL_NONE) return 0;
      // dxilCall appended the grid read. Move it just before the division.
      memmove(bb->insts + k + 1, bb->insts + k, (bb->ninst - k - 1) * sizeof *bb->insts);
      bb->insts[k++] = x;
      m->insts[id] = (DxInst){.kind = IK_BINOP, .ty = DX_TY_I32, .bb = b,
        .op = place ? DX_BIN_UREM : DX_BIN_UDIV, .arg_off = off, .nargs = 2};
    }
  }
  m->fn_used[DX_FN_GROUP_ID] = m->fn_used[DX_FN_FLAT_TID_IN_GROUP] = 0;
  m->gx = width;
  return !m->oom;
}

int dxilSerialize(DxilMod *m, uint8_t **out_dxbc, size_t *out_len) {
  if (!m || m->oom || !out_dxbc || !out_len || m->nblk == 0u) return -1;

  // Ensure metadata integer constants are interned before emitting CONSTANTS_BLOCK!
  DxVal c_1   = dxilConstI32(m, 1u);
  DxVal c_6   = dxilConstI32(m, 6u);
  DxVal c_4   = dxilConstI32(m, 4u);
  DxVal c_gx  = dxilConstI32(m, m->gx);
  DxVal c_gy  = dxilConstI32(m, m->gy);
  DxVal c_gz  = dxilConstI32(m, m->gz);
  DxVal c_0   = dxilConstI32(m, 0u);
  DxVal c_3   = dxilConstI32(m, 3u);
  DxVal c_cbsz = m->root_cb0_bytes ? dxilConstI32(m, m->root_cb0_bytes) : DX_VAL_NONE;
  int mesh = m->stage == DX_STAGE_MS;
  int vertex = m->stage == DX_STAGE_VS;
  if (mesh) {
    dxilConstI32(m, 9);
    dxilConstI32(m, m->verts);
    dxilConstI32(m, m->prims);
    dxilConstI32(m, m->topology);
  }
  if (mesh || vertex) {
    // A raw UAV handle may be used for guest reads through the window.
    if (m->fn_used[DX_FN_RAW_BUF_LOAD_I32] || m->fn_used[DX_FN_RAW_BUF_STORE_I32]) {
      m->sfi0 |= 4;
      m->shader_flags |= 1ull << 16;
    }
  }
  DxVal c_psfl = DX_VAL_NONE;
  if (m->stage != DX_STAGE_CS) {
    uint64_t pf = m->shader_flags;
    if (m->sfi0 & DX_SFI_VPRT_ANY_STAGE) pf |= (1ull << 18);
    if (m->sfi0 & DX_SFI_WAVE_OPS) pf |= (1ull << 19);
    if (m->sfi0 & DX_SFI_INT64_OPS) pf |= (1ull << 20);
    if (m->sfi0 & DX_SFI_ATOMIC_INT64_TYPED) pf |= (1ull << 27);   // ShaderFlags m_bAtomicInt64OnTypedResource
    if (m->sfi0 & DX_SFI_BARYCENTRICS) pf |= (1ull << 22);
    if (m->sfi0 & DX_SFI_NATIVE_16BIT) pf |= (1ull << 5) | (1ull << 23);
    c_psfl = dxilConstI64(m, pf);
    for (uint32_t i = 0; i < m->n_in_sigs; i++) {
      const DxSigElem *se = &m->in_sigs[i];
      (void)dxilConstI32(m, se->id);
      (void)dxilConstI8(m, se->comp_ty);
      (void)dxilConstI8(m, se->sys_val);
      (void)dxilConstI32(m, se->sem_idx);
      (void)dxilConstI8(m, se->interp);
      (void)dxilConstI8(m, se->cols);
      (void)dxilConstI32(m, (uint32_t)se->start_row);
      (void)dxilConstI8(m, (uint8_t)se->start_col);
      if (se->usage_mask) (void)dxilConstI32(m, se->usage_mask);
    }
    for (uint32_t i = 0; i < m->n_out_sigs; i++) {
      const DxSigElem *se = &m->out_sigs[i];
      (void)dxilConstI32(m, se->id);
      (void)dxilConstI8(m, se->comp_ty);
      (void)dxilConstI8(m, se->sys_val);
      (void)dxilConstI32(m, se->sem_idx);
      (void)dxilConstI8(m, se->interp);
      (void)dxilConstI8(m, se->cols);
      (void)dxilConstI32(m, (uint32_t)se->start_row);
      (void)dxilConstI8(m, (uint8_t)se->start_col);
      if (se->usage_mask) (void)dxilConstI32(m, se->usage_mask);
    }
  }
  if (m->oom) return -2;

  // 1. Count declared functions & assign type IDs:
  //    Base types: 0 .. DX_TY_BASE_COUNT-1
  //    main fn type: DX_TY_BASE_COUNT (void())
  //    main fn ptr:  DX_TY_BASE_COUNT + 1 (void()*)
  //    used intrinsic fn types: DX_TY_BASE_COUNT + 2 ..
  uint32_t ty_main = DX_TY_BASE_COUNT;
  uint32_t ty_main_ptr = DX_TY_BASE_COUNT + 1u;
  uint32_t ntypes = DX_TY_BASE_COUNT + 2u;
  uint32_t ty_ro_arr = UINT32_MAX, ty_ro_ptr = UINT32_MAX;
  uint32_t ty_lds_arr = UINT32_MAX, ty_lds_ptr = UINT32_MAX;
  if (m->ro_nwords > 0u) {
    ty_ro_arr = ntypes++;
    ty_ro_ptr = ntypes++;
  }
  if (m->lds_nwords > 0u) {
    ty_lds_arr = ntypes++;
    ty_lds_ptr = ntypes++;
  }
  uint32_t ty_cb_arr = UINT32_MAX, ty_cb_st = UINT32_MAX, ty_cb_ptr = UINT32_MAX;
  if (m->root_cb0_bytes > 0u) {
    ty_cb_arr = ntypes++;
    ty_cb_st  = ntypes++;
    ty_cb_ptr = ntypes++;
  }
  // VS view state stores one output-dependency mask per input scalar.
  // Use a conservative dependency on every input, including padding.
  unsigned vi = 0, vo = 0;
  if (vertex) for (unsigned i = 0; i < m->n_in_sigs; ++i) {
    const DxSigElem *se = &m->in_sigs[i];
    unsigned end = 4u * se->start_row + se->start_col + se->cols;
    if (vi < end) vi = end;
  }
  if (mesh || vertex) for (unsigned i = 0; i < m->n_out_sigs; ++i) {
    const DxSigElem *se = &m->out_sigs[i];
    unsigned end = 4u * se->start_row + se->start_col + se->cols;
    if (vo < end) vo = end;
  }
  unsigned masks = (vo + 31) / 32;
  unsigned view_words = mesh ? 3 : 2 + vi * masks;
  uint32_t ty_view = (mesh || vertex) ? ntypes++ : UINT32_MAX;
  uint32_t next_gid = 0u;
  uint32_t ro_gv_id = UINT32_MAX, lds_gv_id = UINT32_MAX;
  if (m->ro_nwords > 0u)  ro_gv_id  = next_gid++;
  if (m->lds_nwords > 0u) lds_gv_id = next_gid++;
  uint32_t main_val_id = next_gid++;
  for (uint32_t f = 0; f < DX_FN_COUNT; f++) {
    if (m->fn_used[f]) {
      m->fn_type_id[f] = ntypes++;
      m->fn_val_id[f] = next_gid++;
    } else {
      m->fn_type_id[f] = UINT32_MAX;
      m->fn_val_id[f] = UINT32_MAX;
    }
  }

  // 2. Assign global constant value IDs (scalar/undef first, then aggregate ResProps, then global initializers!)
  for (uint32_t i = 0; i < m->nconst; i++) {
    if (m->consts[i].kind != CK_RESPROPS && m->consts[i].kind != CK_RESBIND) m->consts[i].val_id = next_gid++;
  }
  for (uint32_t i = 0; i < m->nconst; i++) {
    if (m->consts[i].kind == CK_RESPROPS || m->consts[i].kind == CK_RESBIND) m->consts[i].val_id = next_gid++;
  }
  uint32_t ro_init_id = UINT32_MAX, lds_init_id = UINT32_MAX, cb_undef_id = UINT32_MAX;
  if (m->ro_nwords > 0u)  ro_init_id  = next_gid++;
  if (m->lds_nwords > 0u) lds_init_id = next_gid++;
  if (m->root_cb0_bytes > 0u) cb_undef_id = next_gid++;
  uint32_t view_id = (mesh || vertex) ? next_gid++ : UINT32_MAX;
  uint32_t nglob = next_gid;

  // 3. Order reachable basic blocks in RPO from block 0 so dominating defs ALWAYS precede uses
  //    (critical when mid-block splits like exec-guarded stores append blocks after later blocks!).
  uint32_t *bb_order = (uint32_t *)malloc(m->nblk * sizeof(uint32_t));
  uint32_t *bb_remap = (uint32_t *)malloc(m->nblk * sizeof(uint32_t));
  uint8_t  *bb_vis   = (uint8_t *)calloc(m->nblk, 1u);
  uint32_t *stk_b    = (uint32_t *)malloc(m->nblk * sizeof(uint32_t));
  uint8_t  *stk_st   = (uint8_t *)malloc(m->nblk * sizeof(uint8_t));
  if (!bb_order || !bb_remap || !bb_vis || !stk_b || !stk_st) {
    free(bb_order); free(bb_remap); free(bb_vis); free(stk_b); free(stk_st);
    return -2;
  }
  for (uint32_t b = 0; b < m->nblk; b++) bb_remap[b] = UINT32_MAX;
  uint32_t npo = 0u, sp = 0u;
  bb_vis[0] = 1u; stk_b[sp] = 0u; stk_st[sp] = 0u; sp++;
  while (sp > 0u) {
    uint32_t b = stk_b[sp - 1u];
    uint8_t st = stk_st[sp - 1u]++;
    const DxBlock *bk = &m->blks[b];
    uint32_t succ[2] = {UINT32_MAX, UINT32_MAX}, ns = 0u;
    if (bk->ninst > 0u) {
      const DxInst *term = &m->insts[bk->insts[bk->ninst - 1u]];
      if (term->kind == IK_BR) { succ[0] = term->op; ns = 1u; }
      else if (term->kind == IK_CONDBR) { succ[0] = term->op; succ[1] = term->flags; ns = 2u; }
    }
    if (st < ns) {
      uint32_t nb = succ[st];
      if (nb < m->nblk && !bb_vis[nb]) {
        bb_vis[nb] = 1u;
        stk_b[sp] = nb; stk_st[sp] = 0u; sp++;
      }
    } else {
      bb_order[npo++] = b;
      sp--;
    }
  }
  // Reverse post-order in place
  for (uint32_t i = 0; i < npo / 2u; i++) {
    uint32_t tmp = bb_order[i];
    bb_order[i] = bb_order[npo - 1u - i];
    bb_order[npo - 1u - i] = tmp;
  }
  for (uint32_t i = 0; i < npo; i++) bb_remap[bb_order[i]] = i;
  free(bb_vis); free(stk_b); free(stk_st);

  // Assign instruction value IDs in exact RPO block emission order (PHIs first, then insts)
  uint32_t cur_vid = nglob;
  for (uint32_t bi = 0; bi < npo; bi++) {
    const DxBlock *bk = &m->blks[bb_order[bi]];
    for (uint32_t k = 0; k < bk->nphi; k++) {
      DxInst *in = &m->insts[bk->phis[k]];
      in->val_id = cur_vid++;
    }
    for (uint32_t k = 0; k < bk->ninst; k++) {
      DxInst *in = &m->insts[bk->insts[k]];
      if (in->ty != DX_TY_VOID) in->val_id = cur_vid++;
      else in->val_id = UINT32_MAX;
    }
  }

  // 4. Emit LLVM 3.7 bitcode
  Bc bc; bcInit(&bc);
  bcEnter(&bc, 8u, 4u); // MODULE_BLOCK_ID = 8
  { uint64_t v = 1u; bcRec(&bc, 1u, &v, 1u); } // VERSION = 1
  bcRecStr(&bc, 2u, "dxil-ms-dx");
  bcRecStr(&bc, 3u, "e-m:e-p:32:32-i1:32-i8:32-i16:32-i32:32-i64:64-f16:16-f32:32-f64:64-n8:16:32:64");

  if (m->wave_helpers) {   // attribute list 1: @main carries "waveops-include-helper-lanes"
    static const char kKey[] = "waveops-include-helper-lanes";
    uint64_t g[3u + sizeof kKey] = {1u /*group*/, 0xffffffffu /*the function*/, 3u /*a text without a value*/};
    for (size_t i = 0; i < sizeof kKey; i++) g[3u + i] = (uint8_t)kKey[i];   // with the closing 0
    bcEnter(&bc, 10u, 3u); bcRec(&bc, 3u, g, (uint32_t)(sizeof g / sizeof *g)); bcEnd(&bc);
    uint64_t one = 1u;
    bcEnter(&bc, 9u, 3u); bcRec(&bc, 2u, &one, 1u); bcEnd(&bc);
  }

  // TYPE_BLOCK_ID = 17
  bcEnter(&bc, 17u, 4u);
  { uint64_t nt = ntypes; bcRec(&bc, 1u, &nt, 1u); }
  bcRec(&bc, 2u, NULL, 0u);                                    // 0: void
  { uint64_t w = 1u;  bcRec(&bc, 7u, &w, 1u); }                // 1: i1
  { uint64_t w = 8u;  bcRec(&bc, 7u, &w, 1u); }                // 2: i8
  { uint64_t w = 16u; bcRec(&bc, 7u, &w, 1u); }                // 3: i16
  { uint64_t w = 32u; bcRec(&bc, 7u, &w, 1u); }                // 4: i32
  { uint64_t w = 64u; bcRec(&bc, 7u, &w, 1u); }                // 5: i64
  bcRec(&bc, 10u, NULL, 0u);                                   // 6: half
  bcRec(&bc, 3u, NULL, 0u);                                    // 7: float
  { uint64_t p[2] = {DX_TY_I8, 0u}; bcRec(&bc, 8u, p, 2u); }   // 8: i8*
  bcRecStr(&bc, 19u, "dx.types.Handle");
  { uint64_t s[2] = {0u, DX_TY_I8PTR}; bcRec(&bc, 20u, s, 2u); } // 9: Handle
  bcRecStr(&bc, 19u, "dx.types.ResourceProperties");
  { uint64_t s[3] = {0u, DX_TY_I32, DX_TY_I32}; bcRec(&bc, 20u, s, 3u); } // 10: ResProps
  bcRecStr(&bc, 19u, "dx.types.CBufRet.f32");
  { uint64_t s[5] = {0u, DX_TY_FLOAT, DX_TY_FLOAT, DX_TY_FLOAT, DX_TY_FLOAT}; bcRec(&bc, 20u, s, 5u); } // 11
  bcRecStr(&bc, 19u, "dx.types.CBufRet.i32");
  { uint64_t s[5] = {0u, DX_TY_I32, DX_TY_I32, DX_TY_I32, DX_TY_I32}; bcRec(&bc, 20u, s, 5u); } // 12
  bcRecStr(&bc, 19u, "dx.types.ResRet.f32");
  { uint64_t s[6] = {0u, DX_TY_FLOAT, DX_TY_FLOAT, DX_TY_FLOAT, DX_TY_FLOAT, DX_TY_I32}; bcRec(&bc, 20u, s, 6u); } // 13
  bcRecStr(&bc, 19u, "dx.types.ResRet.i32");
  { uint64_t s[6] = {0u, DX_TY_I32, DX_TY_I32, DX_TY_I32, DX_TY_I32, DX_TY_I32}; bcRec(&bc, 20u, s, 6u); } // 14
  bcRecStr(&bc, 19u, "dx.types.Dimensions");
  { uint64_t s[5] = {0u, DX_TY_I32, DX_TY_I32, DX_TY_I32, DX_TY_I32}; bcRec(&bc, 20u, s, 5u); } // 15
  { uint64_t v[2] = {4u, DX_TY_I32}; bcRec(&bc, 12u, v, 2u); } // 16: <4 x i32>
  { uint64_t s[3] = {0u, DX_TY_I32, DX_TY_I1}; bcRec(&bc, 18u, s, 3u); } // 17: { i32, i1 } (STRUCT_ANON)
  bcRecStr(&bc, 19u, "dx.types.ResBind");
  { uint64_t s[5] = {0u, DX_TY_I32, DX_TY_I32, DX_TY_I32, DX_TY_I8}; bcRec(&bc, 20u, s, 5u); } // 18: ResBind
  { uint64_t p[2] = {DX_TY_I32, 0u}; bcRec(&bc, 8u, p, 2u); }                                   // 19: i32*
  // main fn & ptr-to-fn
  { uint64_t f[2] = {0u, DX_TY_VOID}; bcRec(&bc, 21u, f, 2u); }
  { uint64_t p[2] = {ty_main, 0u}; bcRec(&bc, 8u, p, 2u); }
  // optional .rodata & LDS array + pointer types
  if (m->ro_nwords > 0u) {
    uint64_t a[2] = {m->ro_nwords, DX_TY_I32}; bcRec(&bc, 11u, a, 2u); // [N x i32]
    uint64_t p[2] = {ty_ro_arr, 0u}; bcRec(&bc, 8u, p, 2u);           // [N x i32]*
  }
  if (m->lds_nwords > 0u) {
    uint64_t a[2] = {m->lds_nwords, DX_TY_I32}; bcRec(&bc, 11u, a, 2u); // [M x i32]
    uint64_t p[2] = {ty_lds_arr, 3u}; bcRec(&bc, 8u, p, 2u);            // [M x i32] addrspace(3)*
  }
  if (m->root_cb0_bytes > 0u) {
    uint64_t a[2] = {(m->root_cb0_bytes + 15u) / 16u, DX_TY_V4I32}; bcRec(&bc, 11u, a, 2u);
    bcRecStr(&bc, 19u, "hostlayout.cb0");
    uint64_t s[2] = {0u, ty_cb_arr}; bcRec(&bc, 20u, s, 2u);
    uint64_t p[2] = {ty_cb_st, 0u}; bcRec(&bc, 8u, p, 2u);
  }
  if (mesh || vertex) { uint64_t a[] = {view_words, DX_TY_I32}; bcRec(&bc, 11, a, 2); }
  // used intrinsic fn types
  for (uint32_t f = 0; f < DX_FN_COUNT; f++) {
    if (!m->fn_used[f]) continue;
    const DxFnSig *sig = &kFnSigs[f];
    uint64_t ops[20];
    ops[0] = 0u; // not vararg
    ops[1] = sig->ret;
    for (uint8_t k = 0; k < sig->nparams; k++) ops[2u + k] = sig->params[k];
    bcRec(&bc, 21u, ops, (uint32_t)(2u + sig->nparams));
  }
  bcEnd(&bc);

  // MODULE_CODE_GLOBALVAR = 7 (emitted BEFORE MODULE_CODE_FUNCTION -> gets val_ids 0..)
  if (m->ro_nwords > 0u) {
    uint64_t g[6] = {ty_ro_ptr, 1u /*isconst*/, (uint64_t)ro_init_id + 1ull, 3u /*Internal*/, 3u /*align 4*/, 0u};
    bcRec(&bc, 7u, g, 6u);
  }
  if (m->lds_nwords > 0u) {
    uint64_t g[6] = {ty_lds_ptr, 0u /*mutable*/, (uint64_t)lds_init_id + 1ull, 3u /*Internal*/, 3u /*align 4*/, 0u};
    bcRec(&bc, 7u, g, 6u);
  }

  // MODULE_CODE_FUNCTION declarations (main_val_id = @main, then intrinsics)
  {
    uint64_t f[14] = {ty_main, 0, 0, 0, m->wave_helpers, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    bcRec(&bc, 8u, f, 14u);
  }
  for (uint32_t fn = 0; fn < DX_FN_COUNT; fn++) {
    if (!m->fn_used[fn]) continue;
    uint64_t f[14] = {m->fn_type_id[fn], 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    bcRec(&bc, 8u, f, 14u);
  }

  // CONSTANTS_BLOCK_ID = 11
  bcEnter(&bc, 11u, 4u);
  uint32_t cur_ty = UINT32_MAX;
  for (int pass = 0; pass < 2; pass++) {
    for (uint32_t i = 0; i < m->nconst; i++) {
      const DxConst *c = &m->consts[i];
      int is_agg = (c->kind == CK_RESPROPS || c->kind == CK_RESBIND);
      if ((pass == 0 && is_agg) || (pass == 1 && !is_agg)) continue;
      if ((uint32_t)c->ty != cur_ty) {
        uint64_t t = c->ty; bcRec(&bc, 1u, &t, 1u); // SETTYPE
        cur_ty = (uint32_t)c->ty;
      }
      if (c->kind == CK_UNDEF) {
        bcRec(&bc, 3u, NULL, 0u);
      } else if (c->kind == CK_INT) {
        if (c->v0 == 0ull) {
          bcRec(&bc, 2u, NULL, 0u); // NULL/zero
        } else {
          int64_t sv = (c->ty == DX_TY_I32) ? (int64_t)(int32_t)(uint32_t)c->v0 :
                       (c->ty == DX_TY_I16) ? (int64_t)(int16_t)(uint16_t)c->v0 :
                       (c->ty == DX_TY_I8)  ? (int64_t)(int8_t)(uint8_t)c->v0 :
                       (c->ty == DX_TY_I1)  ? 1ll : (int64_t)c->v0;
          uint64_t op = bcSvbr(sv);
          bcRec(&bc, 4u, &op, 1u);
        }
      } else if (c->kind == CK_FLOAT) {
        if (c->v0 == 0ull) bcRec(&bc, 2u, NULL, 0u);
        else { uint64_t bits = c->v0; bcRec(&bc, 6u, &bits, 1u); }
      } else if (c->kind == CK_RESPROPS) {
        uint64_t a[2] = {m->consts[c->v0].val_id, m->consts[c->v1].val_id};
        bcRec(&bc, 7u, a, 2u);
      } else if (c->kind == CK_RESBIND) {
        uint64_t a[4] = {m->consts[c->v0].val_id, m->consts[c->v1].val_id, m->consts[c->v2].val_id, m->consts[c->v3].val_id};
        bcRec(&bc, 7u, a, 4u);
      }
    }
  }
  if (m->ro_nwords > 0u) {
    uint64_t t = ty_ro_arr; bcRec(&bc, 1u, &t, 1u); // SETTYPE [N x i32]
    uint64_t *dops = (uint64_t *)malloc((size_t)m->ro_nwords * sizeof(uint64_t));
    if (!dops) { bc.oom = 1; }
    else {
      for (uint32_t i = 0; i < m->ro_nwords; i++) dops[i] = m->ro_words[i];
      bcRec(&bc, 22u, dops, m->ro_nwords); // CST_CODE_DATA
      free(dops);
    }
  }
  if (m->lds_nwords > 0u) {
    uint64_t t = ty_lds_arr; bcRec(&bc, 1u, &t, 1u); // SETTYPE [M x i32]
    bcRec(&bc, 3u, NULL, 0u);                        // CST_CODE_UNDEF
  }
  if (m->root_cb0_bytes > 0u) {
    uint64_t t = ty_cb_ptr; bcRec(&bc, 1u, &t, 1u);
    bcRec(&bc, 3u, NULL, 0u);
  }
  if (mesh || vertex) {
    uint64_t t = ty_view, data[2 + DX_MAX_IN_SIGS * 4 * ((4 * DX_MAX_OUT_SIGS + 31) / 32)] = {vi, vo};
    for (unsigned k = 0; k < vi; ++k)
      for (unsigned j = 0; j < vo; ++j)
        data[2 + k*masks + j/32] |= 1u << (j%32);
    bcRec(&bc, 1, &t, 1);
    bcRec(&bc, 22, data, view_words);
  }
  bcEnd(&bc);

  // VALUE_SYMTAB_BLOCK_ID = 14
  bcEnter(&bc, 14u, 4u);
  if (ro_gv_id != UINT32_MAX)  bcRecIdStr(&bc, 1u, ro_gv_id, "rodata");
  if (lds_gv_id != UINT32_MAX) bcRecIdStr(&bc, 1u, lds_gv_id, "tgsm");
  bcRecIdStr(&bc, 1u, main_val_id, "main");
  for (uint32_t fn = 0; fn < DX_FN_COUNT; fn++) {
    if (m->fn_used[fn]) bcRecIdStr(&bc, 1u, m->fn_val_id[fn], kFnSigs[fn].name);
  }
  bcEnd(&bc);

  // METADATA_BLOCK_ID = 15
  bcEnter(&bc, 15u, 4u);
  uint32_t id_1  = resolveValId(m, c_1);
  uint32_t id_6  = resolveValId(m, c_6);
  uint32_t id_4  = resolveValId(m, c_4);
  if (m->stage != DX_STAGE_CS) {
    MdEmit me = { &bc, 0u };
    uint64_t m_one   = mdVal(&me, DX_TY_I32, id_1);
    uint64_t m_six   = mdVal(&me, DX_TY_I32, id_6);
    uint64_t m_zero  = mdVal(&me, DX_TY_I32, resolveValId(m, c_0));
    uint64_t m_three = mdVal(&me, DX_TY_I32, resolveValId(m, c_3));
    uint64_t ver_ops[2] = {m_one, m_six};
    uint64_t m_ver = mdNode(&me, ver_ops, 2u);
    uint64_t m_ps  = mdStr(&me, mesh ? "ms" : vertex ? "vs" : "ps");
    uint64_t sm_ops[3] = {m_ps, m_six, m_six};
    uint64_t m_sm = mdNode(&me, sm_ops, 3u);
    uint64_t m_main_str = mdStr(&me, "main");
    uint64_t m_main_fn  = mdVal(&me, ty_main_ptr, main_val_id);

    uint64_t m_in_list = 0u;
    if (m->n_in_sigs > 0u) {
      uint64_t iops[DX_MAX_IN_SIGS];
      for (uint32_t i = 0; i < m->n_in_sigs; i++) iops[i] = mdSigElem(&me, m, &m->in_sigs[i], m_one, m_three);
      m_in_list = mdNode(&me, iops, m->n_in_sigs);
    }
    uint64_t m_out_list = 0u;
    if (m->n_out_sigs > 0u) {
      uint64_t oops[DX_MAX_OUT_SIGS];
      for (uint32_t i = 0; i < m->n_out_sigs; i++) oops[i] = mdSigElem(&me, m, &m->out_sigs[i], m_one, m_three);
      m_out_list = mdNode(&me, oops, m->n_out_sigs);
    }
    uint64_t sigs_ops[3] = {m_in_list, m_out_list, 0u};
    uint64_t m_sigs = mdNode(&me, sigs_ops, 3u);

    uint64_t m_res = 0u;
    if (m->root_cb0_bytes > 0u) {
      uint64_t m_cbptr = mdVal(&me, ty_cb_ptr, cb_undef_id);
      uint64_t m_empty = mdStr(&me, "");
      uint64_t m_cbsz  = mdVal(&me, DX_TY_I32, resolveValId(m, c_cbsz));
      uint64_t cb0_ops[8] = {m_zero, m_cbptr, m_empty, m_one, m_zero, m_one, m_cbsz, 0u};
      uint64_t m_cb0 = mdNode(&me, cb0_ops, 8u);
      uint64_t m_cblist = mdNode(&me, &m_cb0, 1u);
      uint64_t res_ops[4] = {0u, 0u, m_cblist, 0u};
      m_res = mdNode(&me, res_ops, 4u);
    }
    uint64_t m_psfl = mdVal(&me, DX_TY_I64, resolveValId(m, c_psfl));
    uint64_t prop_ops[4] = {m_zero, m_psfl};
    if (mesh) {
      uint64_t threads[3] = {mdVal(&me, DX_TY_I32, resolveValId(m, c_gx)),
                             mdVal(&me, DX_TY_I32, resolveValId(m, c_gy)),
                             mdVal(&me, DX_TY_I32, resolveValId(m, c_gz))};
      uint64_t state[] = {mdNode(&me, threads, 3),
                          mdVal(&me, DX_TY_I32, resolveValId(m, dxilConstI32(m, m->verts))),
                          mdVal(&me, DX_TY_I32, resolveValId(m, dxilConstI32(m, m->prims))),
                          mdVal(&me, DX_TY_I32, resolveValId(m, dxilConstI32(m, m->topology))), m_zero};
      prop_ops[2] = mdVal(&me, DX_TY_I32, resolveValId(m, dxilConstI32(m, 9)));
      prop_ops[3] = mdNode(&me, state, 5);
    }
    if (mesh || vertex) {
      uint64_t v = mdVal(&me, ty_view, view_id);
      uint64_t node = mdNode(&me, &v, 1) - 1;
      bcRecStr(&bc, 4, "dx.viewIdState");
      bcRec(&bc, 10, &node, 1);
    }
    uint64_t m_props = mdNode(&me, prop_ops, mesh ? 4u : 2u);
    uint64_t ep_ops[5] = {m_main_fn, m_main_str, m_sigs, m_res, m_props};
    uint64_t m_ep = mdNode(&me, ep_ops, 5u);

    bcRecStr(&bc, 4u, "dx.version");
    { uint64_t r[1] = {m_ver - 1u}; bcRec(&bc, 10u, r, 1u); }
    bcRecStr(&bc, 4u, "dx.shaderModel");
    { uint64_t r[1] = {m_sm - 1u}; bcRec(&bc, 10u, r, 1u); }
    if (m_res) {
      bcRecStr(&bc, 4u, "dx.resources");
      { uint64_t r[1] = {m_res - 1u}; bcRec(&bc, 10u, r, 1u); }
    }
    bcRecStr(&bc, 4u, "dx.entryPoints");
    { uint64_t r[1] = {m_ep - 1u}; bcRec(&bc, 10u, r, 1u); }
  } else {
    uint32_t id_gx = resolveValId(m, c_gx);
    uint32_t id_gy = resolveValId(m, c_gy);
    uint32_t id_gz = resolveValId(m, c_gz);
    { uint64_t r[2] = {DX_TY_I32, id_1};  bcRec(&bc, 2u, r, 2u); } // md 0: i32 1
    { uint64_t r[2] = {DX_TY_I32, id_6};  bcRec(&bc, 2u, r, 2u); } // md 1: i32 6
    { uint64_t r[2] = {1u, 2u};           bcRec(&bc, 3u, r, 2u); } // md 2: !{i32 1, i32 6}
    bcRecStr(&bc, 1u, "cs");                                       // md 3: !"cs"
    { uint64_t r[3] = {4u, 2u, 2u};       bcRec(&bc, 3u, r, 3u); } // md 4: !{!"cs", i32 6, i32 6}
    bcRecStr(&bc, 1u, "main");                                     // md 5: !"main"
    { uint64_t r[2] = {DX_TY_I32, id_4};  bcRec(&bc, 2u, r, 2u); } // md 6: i32 4 (numthreads tag)
    { uint64_t r[2] = {DX_TY_I32, id_gx}; bcRec(&bc, 2u, r, 2u); } // md 7: i32 gx
    { uint64_t r[2] = {DX_TY_I32, id_gy}; bcRec(&bc, 2u, r, 2u); } // md 8: i32 gy
    { uint64_t r[2] = {DX_TY_I32, id_gz}; bcRec(&bc, 2u, r, 2u); } // md 9: i32 gz
    { uint64_t r[3] = {8u, 9u, 10u};      bcRec(&bc, 3u, r, 3u); } // md 10: !{gx, gy, gz}
    { uint64_t r[2] = {7u, 11u};          bcRec(&bc, 3u, r, 2u); } // md 11: !{i32 4, !{gx,gy,gz}}
    { uint64_t r[2] = {ty_main_ptr, main_val_id}; bcRec(&bc, 2u, r, 2u); } // md 12: @main
    uint32_t md_res = 0u, md_entry = 13u;
    if (m->root_cb0_bytes > 0u) {
      uint32_t id_0 = resolveValId(m, c_0);
      uint32_t id_sz = resolveValId(m, c_cbsz);
      { uint64_t r[2] = {DX_TY_I32, id_0};       bcRec(&bc, 2u, r, 2u); } // md 13: i32 0
      { uint64_t r[2] = {ty_cb_ptr, cb_undef_id}; bcRec(&bc, 2u, r, 2u); } // md 14: cb0* undef
      bcRecStr(&bc, 1u, "");                                               // md 15: !""
      { uint64_t r[2] = {DX_TY_I32, id_sz};      bcRec(&bc, 2u, r, 2u); } // md 16: i32 cbsz
      // md 17: !{i32 0, cb0* undef, !"", i32 1 (space), i32 0 (lo), i32 1 (cnt), i32 cbsz, null}
      { uint64_t r[8] = {14u, 15u, 16u, 1u, 14u, 1u, 17u, 0u}; bcRec(&bc, 3u, r, 8u); }
      { uint64_t r[1] = {18u}; bcRec(&bc, 3u, r, 1u); } // md 18: !{!17}
      { uint64_t r[4] = {0u, 0u, 19u, 0u}; bcRec(&bc, 3u, r, 4u); } // md 19: !{null, null, !18, null}
      md_res = 19u; md_entry = 20u;
      { uint64_t r[5] = {13u, 6u, 0u, md_res + 1u, 12u}; bcRec(&bc, 3u, r, 5u); } // md 20: entry
    } else {
      { uint64_t r[5] = {13u, 6u, 0u, 0u, 12u}; bcRec(&bc, 3u, r, 5u); } // md 13: !{@main, !"main", null, null, !11}
    }
    bcRecStr(&bc, 4u, "dx.version");
    { uint64_t r[1] = {2u}; bcRec(&bc, 10u, r, 1u); }
    bcRecStr(&bc, 4u, "dx.shaderModel");
    { uint64_t r[1] = {4u}; bcRec(&bc, 10u, r, 1u); }
    if (m->root_cb0_bytes > 0u) {
      bcRecStr(&bc, 4u, "dx.resources");
      { uint64_t r[1] = {md_res}; bcRec(&bc, 10u, r, 1u); }
    }
    bcRecStr(&bc, 4u, "dx.entryPoints");
    { uint64_t r[1] = {md_entry}; bcRec(&bc, 10u, r, 1u); }
  }
  bcEnd(&bc);

  // FUNCTION_BLOCK_ID = 12 (@main)
  bcEnter(&bc, 12u, 4u);
  { uint64_t nb = npo; bcRec(&bc, 1u, &nb, 1u); }
  uint32_t nv = nglob;
  for (uint32_t bi = 0; bi < npo; bi++) {
    const DxBlock *bk = &m->blks[bb_order[bi]];
    // PHIs first
    for (uint32_t k = 0; k < bk->nphi; k++) {
      const DxInst *in = &m->insts[bk->phis[k]];
      uint64_t stack_ops[129];
      uint32_t need = in->nargs + 1u;
      uint64_t *ops = (need <= 129u) ? stack_ops : (uint64_t *)malloc((size_t)need * sizeof(uint64_t));
      if (!ops) { bc.oom = 1; break; }
      uint32_t no = 0u;
      ops[no++] = in->ty;
      for (uint32_t j = 0; j + 1u < in->nargs; j += 2u) {
        uint32_t pbb_orig = m->args[in->arg_off + j + 1u];
        if (pbb_orig >= m->nblk || bb_remap[pbb_orig] == UINT32_MAX) continue;
        uint32_t vid = resolveValId(m, m->args[in->arg_off + j]);
        ops[no++] = bcSvbr((int64_t)nv - (int64_t)vid);
        ops[no++] = bb_remap[pbb_orig];
      }
      bcRec(&bc, 16u, ops, no);
      if (ops != stack_ops) free(ops);
      nv++;
    }
    // Non-PHI instructions
    for (uint32_t k = 0; k < bk->ninst; k++) {
      const DxInst *in = &m->insts[bk->insts[k]];
      const uint32_t *a = m->args + in->arg_off;
      switch (in->kind) {
        case IK_BINOP: {
          uint64_t ops[4] = {
            (uint64_t)(nv - resolveValId(m, a[0])),
            (uint64_t)(nv - resolveValId(m, a[1])),
            in->op,
            in->flags
          };
          bcRec(&bc, 2u, ops, in->flags ? 4u : 3u);
          nv++;
          break;
        }
        case IK_CAST: {
          uint64_t ops[3] = { (uint64_t)(nv - resolveValId(m, a[0])), in->ty, in->op };
          bcRec(&bc, 3u, ops, 3u);
          nv++;
          break;
        }
        case IK_CMP: {
          uint64_t ops[3] = {
            (uint64_t)(nv - resolveValId(m, a[0])),
            (uint64_t)(nv - resolveValId(m, a[1])),
            in->op
          };
          bcRec(&bc, 28u, ops, 3u);
          nv++;
          break;
        }
        case IK_SELECT: {
          uint64_t ops[3] = {
            (uint64_t)(nv - resolveValId(m, a[0])),
            (uint64_t)(nv - resolveValId(m, a[1])),
            (uint64_t)(nv - resolveValId(m, a[2]))
          };
          bcRec(&bc, 29u, ops, 3u);
          nv++;
          break;
        }
        case IK_EXTRACT: {
          uint64_t ops[2] = { (uint64_t)(nv - resolveValId(m, a[0])), in->op };
          bcRec(&bc, 26u, ops, 2u);
          nv++;
          break;
        }
        case IK_EXTRACTELEMENT: {
          uint64_t ops[2] = {
            (uint64_t)(nv - resolveValId(m, a[0])),
            (uint64_t)(nv - resolveValId(m, a[1]))
          };
          bcRec(&bc, 6u, ops, 2u);
          nv++;
          break;
        }
        case IK_CALL: {
          uint64_t ops[24];
          ops[0] = 0u; // paramattr
          ops[1] = 0u; // cc
          ops[2] = (uint64_t)(nv - m->fn_val_id[in->op]);
          for (uint32_t j = 0; j < in->nargs && j < 20u; j++) {
            ops[3u + j] = (uint64_t)(nv - resolveValId(m, a[j]));
          }
          bcRec(&bc, 34u, ops, 3u + in->nargs);
          if (in->ty != DX_TY_VOID) nv++;
          break;
        }
        case IK_BR: {
          uint64_t ops[1] = { bb_remap[in->op] };
          bcRec(&bc, 11u, ops, 1u);
          break;
        }
        case IK_CONDBR: {
          uint64_t ops[3] = { bb_remap[in->op], bb_remap[in->flags], (uint64_t)(nv - resolveValId(m, a[0])) };
          bcRec(&bc, 11u, ops, 3u);
          break;
        }
        case IK_RET:
          bcRec(&bc, 10u, NULL, 0u);
          break;
        case IK_GEP_RO:
        case IK_GEP_LDS: {
          uint32_t gv_id = (in->kind == IK_GEP_RO) ? ro_gv_id : lds_gv_id;
          uint64_t ops[3] = {
            (uint64_t)(nv - gv_id),
            (uint64_t)(nv - resolveValId(m, a[0])),
            (uint64_t)(nv - resolveValId(m, a[1]))
          };
          bcRec(&bc, 30u, ops, 3u); // FUNC_CODE_INST_INBOUNDS_GEP_OLD
          nv++;
          break;
        }
        case IK_LOAD_I32: {
          uint64_t ops[3] = { (uint64_t)(nv - resolveValId(m, a[0])), 3u /*align 4*/, 0u /*not volatile*/ };
          bcRec(&bc, 20u, ops, 3u); // FUNC_CODE_INST_LOAD
          nv++;
          break;
        }
        case IK_STORE_I32: {
          uint64_t ops[4] = {
            (uint64_t)(nv - resolveValId(m, a[0])),
            (uint64_t)(nv - resolveValId(m, a[1])),
            3u /*align 4*/, 0u /*not volatile*/
          };
          bcRec(&bc, 24u, ops, 4u); // FUNC_CODE_INST_STORE
          break;
        }
        case IK_ATOMICRMW: {
          uint64_t ops[6] = {
            (uint64_t)(nv - resolveValId(m, a[0])),
            (uint64_t)(nv - resolveValId(m, a[1])),
            in->op, 0u /*not volatile*/, 2u /*Monotonic*/, 1u /*CrossThread*/
          };
          bcRec(&bc, 38u, ops, 6u); // FUNC_CODE_INST_ATOMICRMW
          nv++;
          break;
        }
        case IK_CMPXCHG: {
          uint64_t ops[8] = {
            (uint64_t)(nv - resolveValId(m, a[0])),
            (uint64_t)(nv - resolveValId(m, a[1])),
            (uint64_t)(nv - resolveValId(m, a[2])),
            0u /*not volatile*/, 2u /*Monotonic*/, 1u /*CrossThread*/, 2u /*fail Monotonic*/, 0u /*strong*/
          };
          bcRec(&bc, 37u, ops, 8u); // FUNC_CODE_INST_CMPXCHG
          nv++;
          break;
        }
        case IK_ALLOCA_I32: {
          uint64_t ops[4] = { DX_TY_I32PTR, DX_TY_I32, id_1, 3u /*align 4*/ };
          bcRec(&bc, 19u, ops, 4u); // FUNC_CODE_INST_ALLOCA
          nv++;
          break;
        }
        default: break;
      }
    }
  }
  bcEnd(&bc); // end FUNCTION_BLOCK
  bcEnd(&bc); // end MODULE_BLOCK
  free(bb_order);
  free(bb_remap);

  if (bc.oom) { free(bc.buf); return -3; }

  // 5. Wrap in DXBC container (SFI0 + DXIL + modified MD5 hash)
  size_t bc_pad = (bc.len + 3u) & ~3u;
  uint32_t dxil_sz = (uint32_t)(24u + bc_pad);
  uint32_t sfi0_sz = 8u;
  uint32_t hdr_sz = 32u + 2u * 4u;
  uint32_t off0 = hdr_sz;
  uint32_t off1 = off0 + 8u + sfi0_sz;
  uint32_t total = off1 + 8u + dxil_sz;
  uint8_t *buf = (uint8_t *)calloc(1, total);
  if (!buf) { free(bc.buf); return -4; }
  memcpy(buf, "DXBC", 4u);
  uint32_t ver = 1u, nchunks = 2u;
  memcpy(buf + 20, &ver, 4u);
  memcpy(buf + 24, &total, 4u);
  memcpy(buf + 28, &nchunks, 4u);
  memcpy(buf + 32, &off0, 4u);
  memcpy(buf + 36, &off1, 4u);
  memcpy(buf + off0, "SFI0", 4u);
  memcpy(buf + off0 + 4, &sfi0_sz, 4u);
  memcpy(buf + off0 + 8, &m->sfi0, 8u);
  memcpy(buf + off1, "DXIL", 4u);
  memcpy(buf + off1 + 4, &dxil_sz, 4u);
  uint32_t dhdr[6] = {
    ((m->stage == DX_STAGE_MS ? 13u : m->stage == DX_STAGE_VS ? 1u : m->stage == DX_STAGE_PS ? 0u : 5u) << 16) | (6u << 4) | 6u, // SM 6.6
    dxil_sz / 4u,
    0x4C495844u,
    0x00000106u,
    16u,
    (uint32_t)bc.len
  };
  memcpy(buf + off1 + 8, dhdr, 24u);
  memcpy(buf + off1 + 8 + 24, bc.buf, bc.len);
  dxbcHash(buf + 20, total - 20u, buf + 4);
  free(bc.buf);

  *out_dxbc = buf;
  *out_len = total;
  return 0;
}
