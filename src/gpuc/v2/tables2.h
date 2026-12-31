// Shared single-source-of-truth ISA leaf tables for gpuc2 (directly includes gpuc1's .inc tables).
#ifndef XNATIVE_GPUC_V2_TABLES_H
#define XNATIVE_GPUC_V2_TABLES_H

#include <stdint.h>
#include <string.h>

typedef struct { const char *name, *type, *expr, *scc; } V2ScalarRow;
typedef struct { const char *name, *type, *expr; } V2VectorRow;

static const V2ScalarRow v2ScalarRows[] = {
#include "../compile/scalar.inc"
};
enum { V2_NSCALAR_ROWS = (int)(sizeof(v2ScalarRows) / sizeof(v2ScalarRows[0])) };

static const V2VectorRow v2VectorRows[] = {
#include "../compile/vector.inc"
};
enum { V2_NVECTOR_ROWS = (int)(sizeof(v2VectorRows) / sizeof(v2VectorRows[0])) };

// Special vector subops beyond v2VectorRows[] (aux0 >= 0x1000)
enum {
  V2_VSUB_FMA_MIX_F32    = 0x1000u,
  V2_VSUB_FMA_MIXLO_F16  = 0x1001u,
  V2_VSUB_FMA_MIXHI_F16  = 0x1002u,
  V2_VSUB_MAD_U64_U32    = 0x1003u,
  V2_VSUB_CVT_F32_U16    = 0x1004u,
  V2_VSUB_CVT_F32_I16    = 0x1005u,
  V2_VSUB_PK_BASE        = 0x1010u, // 16 packed VOP3P ops (0..15)
};

typedef struct { const char *name; int n; const char *ty, *near_e, *zero_e; } V2PkRow;
static const V2PkRow v2PkRows[] = {
  {"v_pk_add_f16",     2, "half2",   "a + b",                            "g_addz(a, b)"},
  {"v_pk_mul_f16",     2, "half2",   "a * b",                            "g_mulz(a, b)"},
  {"v_pk_fma_f16",     3, "half2",   "fma(a, b, c)",                     "g_fmaz(a, b, c)"},
  {"v_pk_min_f16",     2, "half2",   "g_min(a, b)",                      "g_min(a, b)"},
  {"v_pk_max_f16",     2, "half2",   "g_max(a, b)",                      "g_max(a, b)"},
  {"v_pk_add_u16",     2, "ushort2", "ushort2(a + b)",                   NULL},
  {"v_pk_sub_i16",     2, "ushort2", "ushort2(a - b)",                   NULL},
  {"v_pk_add_i16",     2, "ushort2", "ushort2(a + b)",                   NULL},
  {"v_pk_sub_u16",     2, "ushort2", "ushort2(a - b)",                   NULL},
  {"v_pk_mul_lo_u16",  2, "ushort2", "ushort2(a * b)",                   NULL},
  {"v_pk_lshlrev_b16", 2, "ushort2", "ushort2(b << (a & ushort2(15u)))", NULL},
  {"v_pk_lshrrev_b16", 2, "ushort2", "ushort2(b >> (a & ushort2(15u)))", NULL},
  {"v_pk_min_u16",     2, "ushort2", "min(a, b)",                        NULL},
  {"v_pk_max_u16",     2, "ushort2", "max(a, b)",                        NULL},
  {"v_pk_min_i16",     2, "short2",  "min(a, b)",                        NULL},
  {"v_pk_max_i16",     2, "short2",  "max(a, b)",                        NULL},
};
enum { V2_NPK_ROWS = (int)(sizeof(v2PkRows) / sizeof(v2PkRows[0])) };

static inline int v2FindPkRow(const char *name) {
  for (int i = 0; i < V2_NPK_ROWS; i++)
    if (!strcmp(v2PkRows[i].name, name)) return i;
  return -1;
}

// Special scalar subops beyond v2ScalarRows[] (aux0 >= 0x1000)
enum {
  V2_SSUB_AND32   = 0x1000u,
  V2_SSUB_OR32    = 0x1001u,
  V2_SSUB_XOR32   = 0x1002u,
  V2_SSUB_ANDN232 = 0x1003u,
  V2_SSUB_ORN232  = 0x1004u,
  V2_SSUB_NAND32  = 0x1005u,
  V2_SSUB_NOR32   = 0x1006u,
  V2_SSUB_XNOR32  = 0x1007u,
  V2_SSUB_NOT32   = 0x1008u,
  V2_SSUB_AND64   = 0x1010u,
  V2_SSUB_OR64    = 0x1011u,
  V2_SSUB_XOR64   = 0x1012u,
  V2_SSUB_ANDN264 = 0x1013u,
  V2_SSUB_ORN264  = 0x1014u,
  V2_SSUB_NAND64  = 0x1015u,
  V2_SSUB_NOR64   = 0x1016u,
  V2_SSUB_XNOR64  = 0x1017u,
  V2_SSUB_NOT64   = 0x1018u,
  V2_SSUB_MOVK    = 0x1020u,
};

// Comparison opcodes for V2_OP_CMP (aux0)
typedef enum {
  V2_CMP_F = 0, V2_CMP_LT, V2_CMP_EQ, V2_CMP_LE, V2_CMP_GT, V2_CMP_GE,
  V2_CMP_LG, V2_CMP_O, V2_CMP_U, V2_CMP_NGE, V2_CMP_NLG, V2_CMP_NGT,
  V2_CMP_NLE, V2_CMP_NEQ, V2_CMP_NLT, V2_CMP_NE, V2_CMP_TRU, V2_CMP_CLASS,
} V2CmpOp;

static inline int v2FindScalarRow(const char *name) {
  for (int i = 0; i < V2_NSCALAR_ROWS; i++)
    if (!strcmp(v2ScalarRows[i].name, name)) return i;
  return -1;
}

static inline int v2FindVectorRow(const char *name) {
  for (int i = 0; i < V2_NVECTOR_ROWS; i++)
    if (!strcmp(v2VectorRows[i].name, name)) return i;
  return -1;
}

static const uint16_t v2HalfConsts[9] = {
  0x3800, 0xb800, 0x3c00, 0xbc00, 0x4000, 0xc000, 0x4400, 0xc400, 0x3118
};
static const uint32_t v2FloatConsts[9] = {
  0x3f000000u, 0xbf000000u, 0x3f800000u, 0xbf800000u,
  0x40000000u, 0xc0000000u, 0x40800000u, 0xc0800000u, 0x3e22f983u
};

#endif
