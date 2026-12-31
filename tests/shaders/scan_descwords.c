// Finds shaders that read dwords 4-7 of an RDNA2 image descriptor (T#) as anything but a descriptor; w0-w3 for information. CPU only. gfxImageWords
// keeps the console's words 1-3 but writes (row, generation, ~row, a mark) into w4-w7, so such a shader would see our numbers. For each shader: opens
// the container and decodes all reachable instructions (linearly where an indirect s_setpc_b64 cannot be resolved), builds a CFG with a read/write
// model per instruction, walks back from every image instruction to the loads of its descriptor, and carries MAY, MUST and "overwritten by something
// else" (nont_may) marks forward. No fixed point, a full operand array or spill table, or v_writelane with a dynamic lane counts in
// `precision_losses`. waterfall_eq_cmp: v_cmp_eq of the same descriptor word against its readfirstlane; harmless. confirmed: another use of w4-w7
// where MUST holds, or the dword still goes to an image instruction. unresolved_correlated: a MAY-only use that no path overwrote with something
// else; `--check-clean` counts it as a finding. may_overwritten_reuse: a MAY-only use where another path overwrote the register; listed with
// `--tsv-may-reuse`, an error with `--strict-may`. Exit codes: 0 success (and clean with `--check-clean`), 1 findings (or `--neg` caught its fault),
// 2 usage, I/O, broken container, out of memory, precision loss or a failed self-test.

#include "decode.h"
#include "gpu.h"
#include <CommonCrypto/CommonDigest.h>
#include <dirent.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static void silenceIsaTables(void) {
  (void)isaReserved;
  (void)isaSets;
  (void)isaRows;
}

// Minimal XNW1 worklist header (matches src/gfx/gfx_internal.h)
#define XNW_MAGIC 0x31574E58u
#define XNW_MAX_BLOB (16u << 20)
#define SCAN_MAX_FILE (64u << 20)

typedef struct {
  const void *geometry_lib, *pixel_lib, *compute_lib;
  size_t geometry_bytes, pixel_bytes, compute_bytes;
  uint8_t key[32];
  uint32_t simd, group[3], mesh;
  uint32_t targets;
  uint32_t format[8], depth_format, samples;
  uint8_t blend[8][8], depth[8], stencil_front[4], stencil_back[4];
  uint32_t write_mask[8];
  uint32_t strip_cut;
} XnwExecPipelineDescV1;

typedef struct {
  uint32_t magic;
  uint32_t kind;
  uint32_t um, sm;
  uint32_t want_rect;
  uint32_t has_vfetch_map;
  uint8_t vfetch_slot[32], vfetch_instanced[32];
  uint32_t vfetch_step[32];
  XnwExecPipelineDescV1 desc;
  uint32_t blob_len[3];
} XnwItemHdr;

enum {
  SR_VCC = 106,
  SR_M0 = 124,
  SR_NULL = 125,
  SR_EXEC = 126,
  SR_MAX = 128,
  VR_MAX = 256,
  LANE_MAX = 64,
  MAX_SPILL_V = 32,
  MAX_SREAD = 24,
  MAX_VREAD = 24,
  MAX_SDEF = 16,
  MAX_VDEF = 16,
  MAX_MAGIC_BUCKETS = 32
};

enum {
  USE_NONE = 0,
  USE_ALU_SCALAR,
  USE_ALU_VECTOR,
  USE_STORE,
  USE_MEM_ADDR,
  USE_SAMPLER_DESC,
  USE_BUF_DESC,
  USE_BVH_DESC,
  USE_EXPORT,
  USE_INDIRECT_SGPR,
  USE_WATERFALL_EQ,
};

enum {
  CLASS_CONFIRMED = 0,
  CLASS_UNRESOLVED_CORRELATED = 1,
  CLASS_MAY_OVERWRITTEN_REUSE = 2,
};

static const char *useKindName(int k) {
  switch (k) {
  case USE_ALU_SCALAR:    return "alu_scalar";
  case USE_ALU_VECTOR:    return "alu_vector";
  case USE_STORE:         return "store_or_atomic_data";
  case USE_MEM_ADDR:      return "mem_addr_or_offset";
  case USE_SAMPLER_DESC:  return "sampler_desc";
  case USE_BUF_DESC:      return "buffer_desc";
  case USE_BVH_DESC:      return "bvh_desc";
  case USE_EXPORT:        return "export";
  case USE_INDIRECT_SGPR: return "indirect_sgpr";
  case USE_WATERFALL_EQ:  return "waterfall_eq_cmp";
  default:                return "other";
  }
}

static const char *findingClassName(int c) {
  switch (c) {
  case CLASS_CONFIRMED:             return "confirmed";
  case CLASS_UNRESOLVED_CORRELATED: return "unresolved_correlated";
  case CLASS_MAY_OVERWRITTEN_REUSE: return "may_overwritten_reuse";
  default:                          return "other";
  }
}

static const char *stageName(uint32_t st) {
  switch (st) {
  case GPU_COMPUTE: return "cs";
  case GPU_VERTEX:  return "vs";
  case GPU_PIXEL:   return "ps";
  case GPU_MESH:    return "ms";
  default:          return "unk";
  }
}

// Per-instruction decoded model
typedef struct {
  uint8_t reg;
  uint8_t use_kind;
  uint8_t is_image_desc;
  uint8_t image_word;
} SRead;

typedef struct {
  uint8_t reg;
  uint8_t use_kind;
} VRead;

enum {
  COPY_NONE = 0,
  COPY_S_MOV32,
  COPY_S_MOV64,
  COPY_S_CMOV32,
  COPY_S_CMOV64,
  COPY_S_CSELECT32,
  COPY_S_CSELECT64,
  COPY_V_MOV32,
  COPY_V_RFL32,
  COPY_V_WRITELANE,
  COPY_V_READLANE,
};

typedef struct {
  Inst inst;
  uint32_t pc_words;
  int block;

  SRead sread[MAX_SREAD];
  uint8_t nsread;
  uint8_t sdef[MAX_SDEF];
  uint8_t nsdef;

  VRead vread[MAX_VREAD];
  uint8_t nvread;
  uint8_t vdef[MAX_VDEF];
  uint8_t nvdef;

  uint8_t copy_kind;
  uint8_t copy_dst;
  uint16_t copy_s0;
  uint16_t copy_s1;
  int16_t copy_lane;

  uint8_t is_smem_load; // 1=s_load, 2=s_buffer_load
  uint8_t smem_base;
  uint8_t smem_dst;
  uint8_t smem_cnt;
  uint8_t smem_soff;
  int32_t smem_off;

  uint8_t is_vmem_load;
  uint8_t vmem_dst;
  uint8_t vmem_cnt;

  uint8_t is_img_op;
  uint8_t img_r128;
  uint8_t img_rs;

  uint8_t is_sadd_imm; // 1=s_add_u32 / s_addk_i32, 2=s_addc_u32
  uint8_t sadd_dst;
  uint8_t sadd_src;
  uint32_t sadd_imm;

  uint8_t is_indirect_sread;
  uint8_t is_veq_cmp;
  uint8_t overflow_flag; // non-zero if operand list truncated
} ScanOp;

typedef struct {
  uint32_t first, count;
  int next[2], nnext;
  int *prev, nprev;
} ScanBlock;

static int isValidSgpr(unsigned code) {
  return code < 106 || code == SR_VCC || code == SR_VCC + 1 || code == SR_M0 || code == SR_EXEC || code == SR_EXEC + 1;
}

static void addSRead(ScanOp *o, unsigned reg, int use_kind, int is_img, int img_w) {
  if (!isValidSgpr(reg)) return;
  if (o->nsread >= MAX_SREAD) { o->overflow_flag = 1; return; }
  o->sread[o->nsread++] = (SRead){
    .reg = (uint8_t)reg,
    .use_kind = (uint8_t)use_kind,
    .is_image_desc = (uint8_t)is_img,
    .image_word = (uint8_t)img_w
  };
}

static void addSDef(ScanOp *o, unsigned reg) {
  if (!isValidSgpr(reg)) return;
  for (uint8_t k = 0; k < o->nsdef; k++) if (o->sdef[k] == reg) return;
  if (o->nsdef >= MAX_SDEF) { o->overflow_flag = 1; return; }
  o->sdef[o->nsdef++] = (uint8_t)reg;
}

static void addVRead(ScanOp *o, unsigned vreg, int use_kind) {
  if (vreg >= VR_MAX) return;
  if (o->nvread >= MAX_VREAD) { o->overflow_flag = 1; return; }
  o->vread[o->nvread++] = (VRead){.reg = (uint8_t)vreg, .use_kind = (uint8_t)use_kind};
}

static void addVDef(ScanOp *o, unsigned vreg) {
  if (vreg >= VR_MAX) return;
  for (uint8_t k = 0; k < o->nvdef; k++) if (o->vdef[k] == vreg) return;
  if (o->nvdef >= MAX_VDEF) { o->overflow_flag = 1; return; }
  o->vdef[o->nvdef++] = (uint8_t)vreg;
}

static int decodeSConst(const Inst *i, unsigned code, uint32_t *out) {
  if (code == 255) { *out = i->literal; return 1; }
  if (code >= 128 && code <= 192) { *out = code - 128; return 1; }
  if (code >= 193 && code <= 208) { *out = (uint32_t)(192 - (int)code); return 1; }
  if (code == SR_NULL) { *out = 0; return 1; }
  return 0;
}

static int hasSuffix(const char *s, const char *suf) {
  size_t ls = strlen(s), lf = strlen(suf);
  return ls >= lf && strcmp(s + ls - lf, suf) == 0;
}

static int is64BitName(const char *nm) {
  return hasSuffix(nm, "_b64") || hasSuffix(nm, "_u64") || hasSuffix(nm, "_i64") || hasSuffix(nm, "_f64");
}

static unsigned parseDwordCount(const char *nm) {
  const char *x = strstr(nm, "dwordx");
  if (!x) return 1;
  unsigned v = (unsigned)atoi(x + 6);
  return (v >= 1 && v <= 16) ? v : 1;
}

static unsigned popcnt4(unsigned m) {
  unsigned c = 0;
  for (unsigned k = 0; k < 4; k++) if ((m >> k) & 1u) c++;
  return c;
}

static void addGenericSrc(ScanOp *o, unsigned code, int wide64, int use_kind) {
  if (code >= 256 && code < 512) {
    unsigned v = code - 256;
    addVRead(o, v, use_kind);
    if (wide64 && v + 1 < VR_MAX) addVRead(o, v + 1, use_kind);
  } else if (isValidSgpr(code)) {
    addSRead(o, code, use_kind, 0, 0);
    if (wide64 && isValidSgpr(code + 1)) addSRead(o, code + 1, use_kind, 0, 0);
  }
}

static void analyzeOp(ScanOp *o) {
  const Inst *i = &o->inst;
  const char *nm = i->row->name;
  int enc = i->row->enc;

  switch (enc) {
  case E_SMEM: {
    unsigned base = instField(i, 0, 6) * 2u;
    unsigned dst = instField(i, 6, 7);
    unsigned so = instField(i, 57, 7);
    int32_t off = (int32_t)(instField(i, 32, 21) << 11) >> 11;
    int is_buf = (strncmp(nm, "s_buffer_", 9) == 0);
    int is_load = (strncmp(nm, "s_load_dword", 12) == 0) || (strncmp(nm, "s_buffer_load_dword", 19) == 0);
    int is_store = (strncmp(nm, "s_store_dword", 13) == 0) || (strncmp(nm, "s_buffer_store_dword", 20) == 0);
    int is_atomic = (strstr(nm, "_atomic_") != NULL);
    if (is_load) {
      unsigned cnt = parseDwordCount(nm);
      unsigned bcnt = is_buf ? 4u : 2u;
      for (unsigned k = 0; k < bcnt; k++) addSRead(o, base + k, is_buf ? USE_BUF_DESC : USE_MEM_ADDR, 0, 0);
      if (so != SR_NULL) addSRead(o, so, USE_MEM_ADDR, 0, 0);
      for (unsigned k = 0; k < cnt; k++) addSDef(o, dst + k);
      o->is_smem_load = is_buf ? 2 : 1;
      o->smem_base = (uint8_t)base;
      o->smem_dst = (uint8_t)dst;
      o->smem_cnt = (uint8_t)cnt;
      o->smem_soff = (uint8_t)so;
      o->smem_off = off;
    } else if (is_store || is_atomic) {
      unsigned cnt = parseDwordCount(nm);
      if (is_atomic && hasSuffix(nm, "_x2")) cnt = 2;
      unsigned bcnt = is_buf ? 4u : 2u;
      for (unsigned k = 0; k < bcnt; k++) addSRead(o, base + k, is_buf ? USE_BUF_DESC : USE_MEM_ADDR, 0, 0);
      if (so != SR_NULL) addSRead(o, so, USE_MEM_ADDR, 0, 0);
      for (unsigned k = 0; k < cnt; k++) addSRead(o, dst + k, USE_STORE, 0, 0);
      if (is_atomic && instField(i, 16, 1)) {
        for (unsigned k = 0; k < cnt; k++) addSDef(o, dst + k);
      }
    } else if (!strcmp(nm, "s_memtime") || !strcmp(nm, "s_memrealtime")) {
      addSDef(o, dst);
      addSDef(o, dst + 1);
    }
    break;
  }

  case E_MIMG: {
    unsigned rs = instField(i, 48, 5) * 4u;
    unsigned ss = instField(i, 53, 5) * 4u;
    unsigned r128 = instField(i, 15, 1);
    unsigned dmask = instField(i, 8, 4);
    unsigned vaddr = instField(i, 32, 8);
    unsigned vdata = instField(i, 40, 8);
    unsigned nsa = instField(i, 1, 2);
    unsigned d16 = instField(i, 63, 1);

    if (strncmp(nm, "image_bvh", 9) == 0) {
      for (unsigned k = 0; k < 4; k++) addSRead(o, rs + k, USE_BVH_DESC, 0, 0);
      addVRead(o, vaddr, USE_MEM_ADDR);
      if (nsa) {
        for (unsigned k = 0; k < nsa * 4u && k < 12u; k++) {
          uint32_t w = i->word[2 + k / 4];
          addVRead(o, (w >> (8 * (k % 4))) & 255u, USE_MEM_ADDR);
        }
      } else {
        for (unsigned k = 1; k < 12u; k++) addVRead(o, vaddr + k, USE_MEM_ADDR);
      }
      for (unsigned k = 0; k < 4; k++) addVDef(o, vdata + k);
      break;
    }

    o->is_img_op = 1;
    o->img_r128 = (uint8_t)r128;
    o->img_rs = (uint8_t)rs;
    unsigned twords = r128 ? 4u : 8u;
    for (unsigned k = 0; k < twords; k++) addSRead(o, rs + k, USE_NONE, 1, (int)k);

    int has_sampler = (strstr(nm, "sample") != NULL) || (strstr(nm, "gather4") != NULL) || !strcmp(nm, "image_get_lod");
    if (has_sampler) {
      for (unsigned k = 0; k < 4; k++) addSRead(o, ss + k, USE_SAMPLER_DESC, 0, 0);
    }

    addVRead(o, vaddr, USE_MEM_ADDR);
    if (nsa) {
      for (unsigned k = 0; k < nsa * 4u && k < 12u; k++) {
        uint32_t w = i->word[2 + k / 4];
        addVRead(o, (w >> (8 * (k % 4))) & 255u, USE_MEM_ADDR);
      }
    } else {
      for (unsigned k = 1; k < 4u; k++) addVRead(o, vaddr + k, USE_MEM_ADDR);
    }

    int is_store = (strstr(nm, "store") != NULL);
    int is_atomic = (strncmp(nm, "image_atomic_", 13) == 0);
    unsigned ncomp = popcnt4(dmask);
    if (strstr(nm, "gather4")) ncomp = 4;
    if (ncomp == 0) ncomp = 1;
    unsigned vcnt = d16 ? ((ncomp + 1u) / 2u) : ncomp;
    if (is_store) {
      for (unsigned k = 0; k < vcnt; k++) addVRead(o, vdata + k, USE_STORE);
    } else if (is_atomic) {
      unsigned acnt = strstr(nm, "cmpswap") ? 2u : 1u;
      for (unsigned k = 0; k < acnt; k++) addVRead(o, vdata + k, USE_STORE);
      if (instField(i, 13, 1)) {
        for (unsigned k = 0; k < acnt; k++) addVDef(o, vdata + k);
      }
    } else {
      for (unsigned k = 0; k < vcnt; k++) addVDef(o, vdata + k);
    }
    break;
  }

  case E_MUBUF:
  case E_MTBUF: {
    unsigned rs = instField(i, 48, 5) * 4u;
    unsigned so = instField(i, 56, 8);
    unsigned vaddr = instField(i, 32, 8);
    unsigned vdata = instField(i, 40, 8);
    unsigned offen = instField(i, 12, 1), idxen = instField(i, 13, 1);
    for (unsigned k = 0; k < 4; k++) addSRead(o, rs + k, USE_BUF_DESC, 0, 0);
    if (so != SR_NULL) addSRead(o, so, USE_MEM_ADDR, 0, 0);
    if (idxen) addVRead(o, vaddr, USE_MEM_ADDR);
    if (offen) addVRead(o, vaddr + idxen, USE_MEM_ADDR);
    int is_load = (strstr(nm, "_load_") != NULL);
    int is_store = (strstr(nm, "_store_") != NULL);
    int is_atomic = (strstr(nm, "_atomic_") != NULL);
    unsigned cnt = parseDwordCount(nm);
    if (strstr(nm, "_xyzw")) cnt = 4;
    else if (strstr(nm, "_xyz")) cnt = 3;
    else if (strstr(nm, "_xy")) cnt = 2;
    else if (strstr(nm, "_x")) cnt = 1;
    if (is_load) {
      for (unsigned k = 0; k < cnt; k++) addVDef(o, vdata + k);
      o->is_vmem_load = 1;
      o->vmem_dst = (uint8_t)vdata;
      o->vmem_cnt = (uint8_t)cnt;
    } else if (is_store) {
      for (unsigned k = 0; k < cnt; k++) addVRead(o, vdata + k, USE_STORE);
    } else if (is_atomic) {
      unsigned acnt = strstr(nm, "cmpswap") ? 2u : 1u;
      for (unsigned k = 0; k < acnt; k++) addVRead(o, vdata + k, USE_STORE);
      if (instField(i, 14, 1)) {
        for (unsigned k = 0; k < acnt; k++) addVDef(o, vdata + k);
      }
    }
    break;
  }

  case E_FLAT:
  case E_FLAT_GLBL:
  case E_FLAT_SCRATCH: {
    unsigned vaddr = instField(i, 32, 8);
    unsigned vdata = instField(i, 40, 8);
    unsigned saddr = instField(i, 48, 7);
    unsigned vdst = instField(i, 56, 8);
    if (enc == E_FLAT_GLBL && saddr != SR_NULL) {
      addSRead(o, saddr, USE_MEM_ADDR, 0, 0);
      addSRead(o, saddr + 1, USE_MEM_ADDR, 0, 0);
      addVRead(o, vaddr, USE_MEM_ADDR);
    } else if (enc == E_FLAT_SCRATCH) {
      if (saddr != SR_NULL) addSRead(o, saddr, USE_MEM_ADDR, 0, 0);
      addVRead(o, vaddr, USE_MEM_ADDR);
    } else {
      addVRead(o, vaddr, USE_MEM_ADDR);
      addVRead(o, vaddr + 1, USE_MEM_ADDR);
    }
    int is_load = (strstr(nm, "_load_") != NULL);
    int is_store = (strstr(nm, "_store_") != NULL);
    int is_atomic = (strstr(nm, "_atomic_") != NULL);
    unsigned cnt = parseDwordCount(nm);
    if (is_load) {
      for (unsigned k = 0; k < cnt; k++) addVDef(o, vdst + k);
      o->is_vmem_load = 1;
      o->vmem_dst = (uint8_t)vdst;
      o->vmem_cnt = (uint8_t)cnt;
    } else if (is_store) {
      for (unsigned k = 0; k < cnt; k++) addVRead(o, vdata + k, USE_STORE);
    } else if (is_atomic) {
      unsigned acnt = strstr(nm, "cmpswap") ? 2u : 1u;
      for (unsigned k = 0; k < acnt; k++) addVRead(o, vdata + k, USE_STORE);
      if (instField(i, 16, 1)) {
        for (unsigned k = 0; k < acnt; k++) addVDef(o, vdst + k);
      }
    }
    break;
  }

  case E_SOP1: {
    unsigned dst = instField(i, 16, 7);
    unsigned s0 = instField(i, 0, 8);
    int dst64 = is64BitName(nm) && strncmp(nm, "s_bcnt", 6) != 0 && strncmp(nm, "s_ff", 4) != 0 && strncmp(nm, "s_flbit", 7) != 0;
    int src64 = is64BitName(nm) && strcmp(nm, "s_bitreplicate_b64_b32") != 0 && strcmp(nm, "s_getpc_b64") != 0;
    if (!strcmp(nm, "s_mov_b32")) {
      o->copy_kind = COPY_S_MOV32;
      o->copy_dst = (uint8_t)dst;
      o->copy_s0 = isValidSgpr(s0) ? (uint16_t)s0 : 0xffffu;
      addSRead(o, s0, USE_NONE, 0, 0);
      addSDef(o, dst);
    } else if (!strcmp(nm, "s_mov_b64")) {
      o->copy_kind = COPY_S_MOV64;
      o->copy_dst = (uint8_t)dst;
      o->copy_s0 = isValidSgpr(s0) ? (uint16_t)s0 : 0xffffu;
      addSRead(o, s0, USE_NONE, 0, 0);
      addSRead(o, s0 + 1, USE_NONE, 0, 0);
      addSDef(o, dst);
      addSDef(o, dst + 1);
    } else if (!strcmp(nm, "s_cmov_b32")) {
      o->copy_kind = COPY_S_CMOV32;
      o->copy_dst = (uint8_t)dst;
      o->copy_s0 = isValidSgpr(s0) ? (uint16_t)s0 : 0xffffu;
      addSRead(o, s0, USE_NONE, 0, 0);
      addSDef(o, dst);
    } else if (!strcmp(nm, "s_cmov_b64")) {
      o->copy_kind = COPY_S_CMOV64;
      o->copy_dst = (uint8_t)dst;
      o->copy_s0 = isValidSgpr(s0) ? (uint16_t)s0 : 0xffffu;
      addSRead(o, s0, USE_NONE, 0, 0);
      addSRead(o, s0 + 1, USE_NONE, 0, 0);
      addSDef(o, dst);
      addSDef(o, dst + 1);
    } else if (!strcmp(nm, "s_movrels_b32") || !strcmp(nm, "s_movrels_b64")) {
      o->is_indirect_sread = 1;
      addSRead(o, s0, USE_INDIRECT_SGPR, 0, 0);
      addSDef(o, dst);
      if (dst64) addSDef(o, dst + 1);
    } else if (!strcmp(nm, "s_getpc_b64")) {
      addSDef(o, dst);
      addSDef(o, dst + 1);
    } else if (!strcmp(nm, "s_setpc_b64") || !strcmp(nm, "s_rfe_b64")) {
      addSRead(o, s0, USE_ALU_SCALAR, 0, 0);
      addSRead(o, s0 + 1, USE_ALU_SCALAR, 0, 0);
    } else {
      addSRead(o, s0, USE_ALU_SCALAR, 0, 0);
      if (src64) addSRead(o, s0 + 1, USE_ALU_SCALAR, 0, 0);
      if (!strncmp(nm, "s_bitset", 8)) {
        addSRead(o, dst, USE_ALU_SCALAR, 0, 0);
        if (dst64) addSRead(o, dst + 1, USE_ALU_SCALAR, 0, 0);
      }
      addSDef(o, dst);
      if (dst64) addSDef(o, dst + 1);
      if (strstr(nm, "_saveexec_") || strstr(nm, "_wrexec_")) {
        addSDef(o, SR_EXEC);
        if (dst64) addSDef(o, SR_EXEC + 1);
      }
    }
    break;
  }

  case E_SOP2: {
    unsigned dst = instField(i, 16, 7);
    unsigned s0 = instField(i, 0, 8);
    unsigned s1 = instField(i, 8, 8);
    int is64 = is64BitName(nm);
    int s0_64 = is64 && strcmp(nm, "s_bfm_b64") != 0;
    int s1_64 = is64 && strcmp(nm, "s_lshl_b64") != 0 && strcmp(nm, "s_lshr_b64") != 0 &&
                strcmp(nm, "s_ashr_i64") != 0 && strcmp(nm, "s_bfm_b64") != 0 &&
                strcmp(nm, "s_bfe_u64") != 0 && strcmp(nm, "s_bfe_i64") != 0;
    if (!strcmp(nm, "s_cselect_b32")) {
      o->copy_kind = COPY_S_CSELECT32;
      o->copy_dst = (uint8_t)dst;
      o->copy_s0 = isValidSgpr(s0) ? (uint16_t)s0 : 0xffffu;
      o->copy_s1 = isValidSgpr(s1) ? (uint16_t)s1 : 0xffffu;
      addSRead(o, s0, USE_NONE, 0, 0);
      addSRead(o, s1, USE_NONE, 0, 0);
      addSDef(o, dst);
    } else if (!strcmp(nm, "s_cselect_b64")) {
      o->copy_kind = COPY_S_CSELECT64;
      o->copy_dst = (uint8_t)dst;
      o->copy_s0 = isValidSgpr(s0) ? (uint16_t)s0 : 0xffffu;
      o->copy_s1 = isValidSgpr(s1) ? (uint16_t)s1 : 0xffffu;
      addSRead(o, s0, USE_NONE, 0, 0);
      addSRead(o, s0 + 1, USE_NONE, 0, 0);
      addSRead(o, s1, USE_NONE, 0, 0);
      addSRead(o, s1 + 1, USE_NONE, 0, 0);
      addSDef(o, dst);
      addSDef(o, dst + 1);
    } else {
      addSRead(o, s0, USE_ALU_SCALAR, 0, 0);
      if (s0_64) addSRead(o, s0 + 1, USE_ALU_SCALAR, 0, 0);
      addSRead(o, s1, USE_ALU_SCALAR, 0, 0);
      if (s1_64) addSRead(o, s1 + 1, USE_ALU_SCALAR, 0, 0);
      addSDef(o, dst);
      if (is64) addSDef(o, dst + 1);
      if (!strcmp(nm, "s_add_u32") || !strcmp(nm, "s_addc_u32")) {
        uint32_t imm = 0;
        if (isValidSgpr(s0) && decodeSConst(i, s1, &imm)) {
          o->is_sadd_imm = !strcmp(nm, "s_add_u32") ? 1 : 2;
          o->sadd_dst = (uint8_t)dst;
          o->sadd_src = (uint8_t)s0;
          o->sadd_imm = imm;
        } else if (isValidSgpr(s1) && decodeSConst(i, s0, &imm)) {
          o->is_sadd_imm = !strcmp(nm, "s_add_u32") ? 1 : 2;
          o->sadd_dst = (uint8_t)dst;
          o->sadd_src = (uint8_t)s1;
          o->sadd_imm = imm;
        }
      }
    }
    break;
  }

  case E_SOPC: {
    unsigned s0 = instField(i, 0, 8);
    unsigned s1 = instField(i, 8, 8);
    int is64 = is64BitName(nm);
    addSRead(o, s0, USE_ALU_SCALAR, 0, 0);
    if (is64) addSRead(o, s0 + 1, USE_ALU_SCALAR, 0, 0);
    addSRead(o, s1, USE_ALU_SCALAR, 0, 0);
    if (is64 && strncmp(nm, "s_bitcmp", 8) != 0) addSRead(o, s1 + 1, USE_ALU_SCALAR, 0, 0);
    break;
  }

  case E_SOPK: {
    unsigned dst = instField(i, 16, 7);
    if (!strcmp(nm, "s_movk_i32") || !strcmp(nm, "s_getreg_b32")) {
      addSDef(o, dst);
    } else if (!strcmp(nm, "s_cmovk_i32") || !strcmp(nm, "s_addk_i32") || !strcmp(nm, "s_mulk_i32")) {
      addSRead(o, dst, USE_ALU_SCALAR, 0, 0);
      addSDef(o, dst);
      if (!strcmp(nm, "s_addk_i32")) {
        o->is_sadd_imm = 1;
        o->sadd_dst = (uint8_t)dst;
        o->sadd_src = (uint8_t)dst;
        o->sadd_imm = (uint32_t)(int32_t)(int16_t)instField(i, 0, 16);
      }
    } else if (!strncmp(nm, "s_cmpk_", 7) || !strcmp(nm, "s_setreg_b32")) {
      addSRead(o, dst, USE_ALU_SCALAR, 0, 0);
    } else if (!strcmp(nm, "s_call_b64")) {
      addSDef(o, dst);
      addSDef(o, dst + 1);
    }
    break;
  }

  case E_SOPP:
    break;

  case E_VOP1:
  case E_VOP2:
  case E_VOPC:
  case E_VOP3:
  case E_VOP3P: {
    int is_v3 = (enc == E_VOP3 || enc == E_VOP3P);
    int is_cmp = (enc == E_VOPC) || (strncmp(nm, "v_cmp", 5) == 0);
    int wide64 = is64BitName(nm);
    unsigned dst = is_v3 ? instField(i, 0, 8) : instField(i, 17, 8);
    unsigned s0 = 0, s1 = 0, s2 = 0;
    int has_s0 = 0, has_s1 = 0, has_s2 = 0;

    if (is_v3) {
      s0 = instField(i, 32, 9);
      s1 = instField(i, 41, 9);
      s2 = instField(i, 50, 9);
      for (unsigned f = 0; f < i->row->fields; f++) {
        unsigned at = i->row->field[f].at;
        if (at == 32) has_s0 = 1;
        else if (at == 41) has_s1 = 1;
        else if (at == 50) has_s2 = 1;
      }
    } else if (i->form == FORM_SDWA) {
      uint32_t d = i->word[1];
      s0 = (d & 255u) + ((d >> 23 & 1u) ? 0u : 256u);
      has_s0 = 1;
      if (enc != E_VOP1) {
        s1 = instField(i, 9, 8) + ((d >> 31 & 1u) ? 0u : 256u);
        has_s1 = 1;
      }
    } else if (i->form == FORM_DPP8 || i->form == FORM_DPP16) {
      s0 = (i->word[1] & 255u) + 256u;
      has_s0 = 1;
      if (enc != E_VOP1) {
        s1 = instField(i, 9, 8) + 256u;
        has_s1 = 1;
      }
    } else {
      if (i->row->fields > 0) { s0 = instField(i, 0, 9); has_s0 = 1; }
      if (enc == E_VOP2 || enc == E_VOPC) { s1 = instField(i, 9, 8) + 256u; has_s1 = 1; }
    }

    if (!strcmp(nm, "v_readfirstlane_b32")) {
      o->copy_kind = COPY_V_RFL32;
      o->copy_dst = (uint8_t)dst;
      o->copy_s0 = (s0 >= 256 && s0 < 512) ? (uint16_t)s0 : (isValidSgpr(s0) ? (uint16_t)s0 : 0xffffu);
      addGenericSrc(o, s0, 0, USE_NONE);
      addSDef(o, dst);
      break;
    }
    if (!strcmp(nm, "v_writelane_b32")) {
      o->copy_kind = COPY_V_WRITELANE;
      o->copy_dst = (uint8_t)dst;
      o->copy_s0 = (s0 >= 256 && s0 < 512) ? (uint16_t)s0 : (isValidSgpr(s0) ? (uint16_t)s0 : 0xffffu);
      uint32_t lane = 0;
      if (decodeSConst(i, s1, &lane) && lane < LANE_MAX) o->copy_lane = (int16_t)lane;
      else o->copy_lane = -1;
      addGenericSrc(o, s0, 0, USE_NONE);
      if (o->copy_lane < 0) addGenericSrc(o, s1, 0, USE_ALU_VECTOR);
      break;
    }
    if (!strcmp(nm, "v_readlane_b32")) {
      o->copy_kind = COPY_V_READLANE;
      o->copy_dst = (uint8_t)dst;
      o->copy_s0 = (s0 >= 256 && s0 < 512) ? (uint16_t)s0 : (isValidSgpr(s0) ? (uint16_t)s0 : 0xffffu);
      uint32_t lane = 0;
      if (decodeSConst(i, s1, &lane) && lane < LANE_MAX) o->copy_lane = (int16_t)lane;
      else o->copy_lane = -1;
      addGenericSrc(o, s0, 0, USE_NONE);
      if (o->copy_lane < 0) addGenericSrc(o, s1, 0, USE_ALU_VECTOR);
      addSDef(o, dst);
      break;
    }
    int plain_vmov = !strcmp(nm, "v_mov_b32") && i->form == FORM_PLAIN &&
                     (!is_v3 || (instField(i, 8, 3) == 0 && instField(i, 15, 1) == 0 &&
                                 instField(i, 59, 2) == 0 && instField(i, 61, 3) == 0));
    if (plain_vmov) {
      o->copy_kind = COPY_V_MOV32;
      o->copy_dst = (uint8_t)dst;
      o->copy_s0 = (s0 >= 256 && s0 < 512) ? (uint16_t)s0 : (isValidSgpr(s0) ? (uint16_t)s0 : 0xffffu);
      addGenericSrc(o, s0, 0, USE_NONE);
      addVDef(o, dst);
      break;
    }

    if (!strcmp(nm, "v_cmp_eq_u64") || !strcmp(nm, "v_cmp_eq_u32") ||
        !strcmp(nm, "v_cmp_eq_i64") || !strcmp(nm, "v_cmp_eq_i32") ||
        !strcmp(nm, "v_cmpx_eq_u64") || !strcmp(nm, "v_cmpx_eq_u32")) {
      o->is_veq_cmp = 1;
    }

    if (has_s0) addGenericSrc(o, s0, wide64, USE_ALU_VECTOR);
    if (has_s1) addGenericSrc(o, s1, wide64, USE_ALU_VECTOR);
    if (has_s2) addGenericSrc(o, s2, wide64, USE_ALU_VECTOR);
    if (strstr(nm, "mac_") || strstr(nm, "fmac_")) addVRead(o, dst, USE_ALU_VECTOR);
    if (!strcmp(nm, "v_swap_b32")) {
      addVRead(o, dst, USE_ALU_VECTOR);
      addVDef(o, dst);
      if (s0 >= 256 && s0 < 512) addVDef(o, s0 - 256);
      break;
    }

    if (is_cmp) {
      unsigned sdst = is_v3 ? dst : SR_VCC;
      if (i->form == FORM_SDWA && (i->word[1] >> 15 & 1u)) sdst = (i->word[1] >> 8) & 127u;
      addSDef(o, sdst);
      addSDef(o, sdst + 1);
      if (strncmp(nm, "v_cmpx_", 7) == 0) {
        addSDef(o, SR_EXEC);
        addSDef(o, SR_EXEC + 1);
      }
    } else {
      addVDef(o, dst);
      if (wide64 && !strstr(nm, "_i32_") && !strstr(nm, "_u32_") && !strstr(nm, "_f32_") && !strstr(nm, "_b32_"))
        addVDef(o, dst + 1);
      if (i->row->flags & F_SDST) {
        unsigned sdst = is_v3 ? instField(i, 8, 7) : SR_VCC;
        addSDef(o, sdst);
        addSDef(o, sdst + 1);
      }
    }
    break;
  }

  case E_DS: {
    unsigned vaddr = instField(i, 32, 8);
    unsigned vd0 = instField(i, 40, 8);
    unsigned vd1 = instField(i, 48, 8);
    unsigned vdst = instField(i, 56, 8);
    int is_write = (strncmp(nm, "ds_write", 8) == 0);
    int is_read = (strncmp(nm, "ds_read", 7) == 0);
    int is_perm = (strstr(nm, "permute") != NULL || strstr(nm, "swizzle") != NULL);
    int is_ds64 = (strstr(nm, "_b64") != NULL || strstr(nm, "_u64") != NULL ||
                   strstr(nm, "_i64") != NULL || strstr(nm, "_f64") != NULL);
    addVRead(o, vaddr, is_perm ? USE_ALU_VECTOR : USE_MEM_ADDR);
    if (is_write) {
      if (strstr(nm, "write2")) {
        addVRead(o, vd0, USE_STORE);
        addVRead(o, vd1, USE_STORE);
        if (is_ds64) { addVRead(o, vd0 + 1, USE_STORE); addVRead(o, vd1 + 1, USE_STORE); }
      } else {
        addVRead(o, vd0, USE_STORE);
        if (is_ds64) addVRead(o, vd0 + 1, USE_STORE);
        if (strstr(nm, "b96")) { addVRead(o, vd0 + 1, USE_STORE); addVRead(o, vd0 + 2, USE_STORE); }
        if (strstr(nm, "b128")) { addVRead(o, vd0 + 1, USE_STORE); addVRead(o, vd0 + 2, USE_STORE); addVRead(o, vd0 + 3, USE_STORE); }
      }
    } else if (is_perm) {
      if (strstr(nm, "permute")) addVRead(o, vd0, USE_ALU_VECTOR);
      addVDef(o, vdst);
    } else if (is_read) {
      unsigned cnt = strstr(nm, "b128") ? 4u : strstr(nm, "b96") ? 3u :
                     (strstr(nm, "read2") ? (is_ds64 ? 4u : 2u) : (is_ds64 ? 2u : 1u));
      for (unsigned k = 0; k < cnt; k++) addVDef(o, vdst + k);
    } else {
      // DS atomics: cmpst / mskor take two data operands (vd0, vd1); 64-bit variants take 2 dwords each.
      addVRead(o, vd0, USE_STORE);
      if (is_ds64) addVRead(o, vd0 + 1, USE_STORE);
      if (strstr(nm, "cmpst") || strstr(nm, "mskor") || strstr(nm, "wrxchg2")) {
        addVRead(o, vd1, USE_STORE);
        if (is_ds64) addVRead(o, vd1 + 1, USE_STORE);
      }
      if (strstr(nm, "_rtn")) {
        addVDef(o, vdst);
        if (is_ds64 || strstr(nm, "wrxchg2")) addVDef(o, vdst + 1);
      }
    }
    break;
  }

  case E_VINTRP: {
    unsigned vsrc = instField(i, 0, 8);
    unsigned vdst = instField(i, 18, 8);
    addVRead(o, vsrc, USE_ALU_VECTOR);
    addVDef(o, vdst);
    break;
  }

  case E_EXP: {
    unsigned en = instField(i, 0, 4);
    unsigned compr = instField(i, 10, 1);
    unsigned v0 = instField(i, 32, 8), v1 = instField(i, 40, 8), v2 = instField(i, 48, 8), v3 = instField(i, 56, 8);
    if (compr) {
      if (en & 3u) addVRead(o, v0, USE_EXPORT);
      if (en & 12u) addVRead(o, v1, USE_EXPORT);
    } else {
      if (en & 1u) addVRead(o, v0, USE_EXPORT);
      if (en & 2u) addVRead(o, v1, USE_EXPORT);
      if (en & 4u) addVRead(o, v2, USE_EXPORT);
      if (en & 8u) addVRead(o, v3, USE_EXPORT);
    }
    break;
  }

  default:
    break;
  }
}

// CFG builder
static int isSetpcOp(const Inst *i) { return i->row->enc == E_SOP1 && i->row->op == 32; }
static int isBranchOp(const Inst *i) {
  return (i->row->enc == E_SOPP && i->row->op >= 2 && i->row->op <= 9 && i->row->op != 3) || isSetpcOp(i);
}
static int endsBlockOp(const Inst *i) {
  return (i->row->enc == E_SOPP && (i->row->op == 1 || i->row->op == 2)) || isSetpcOp(i);
}

static int resolveFarJumpLocal(const Inst *hist, const uint32_t *hpc, int hn, const Inst *setpc,
                               uint32_t nwords, uint32_t *out_to) {
  unsigned reg = instField(setpc, 0, 8);
  if (reg >= 105) return 0;
  int state = 0, is_sub = 0;
  uint32_t imm_lo = 0, imm_hi = 0, getpc_next = 0;
  for (int k = hn - 1; k >= 0 && k >= hn - 6; k--) {
    const Inst *p = &hist[k];
    const char *nm = p->row->name;
    if (!strcmp(nm, "s_nop") || !strcmp(nm, "s_clause") || !strncmp(nm, "s_waitcnt", 9)) continue;
    if (state == 0) {
      int ac = !strcmp(nm, "s_addc_u32"), sb = !strcmp(nm, "s_subb_u32");
      if (!ac && !sb) return 0;
      unsigned d = instField(p, 16, 7), s0 = instField(p, 0, 8), s1 = instField(p, 8, 8);
      if (d != reg + 1) return 0;
      if (s0 == reg + 1 && decodeSConst(p, s1, &imm_hi)) {}
      else if (ac && s1 == reg + 1 && decodeSConst(p, s0, &imm_hi)) {}
      else return 0;
      is_sub = sb;
      state = 1;
    } else if (state == 1) {
      int ok = is_sub ? !strcmp(nm, "s_sub_u32") : !strcmp(nm, "s_add_u32");
      if (!ok) return 0;
      unsigned d = instField(p, 16, 7), s0 = instField(p, 0, 8), s1 = instField(p, 8, 8);
      if (d != reg) return 0;
      if (s0 == reg && decodeSConst(p, s1, &imm_lo)) {}
      else if (!is_sub && s1 == reg && decodeSConst(p, s0, &imm_lo)) {}
      else return 0;
      state = 2;
    } else if (state == 2) {
      if (strcmp(nm, "s_getpc_b64") != 0 || instField(p, 16, 7) != reg) return 0;
      getpc_next = hpc[k] + p->words;
      state = 3;
      break;
    }
  }
  if (state != 3) return 0;
  uint64_t uoff = ((uint64_t)imm_hi << 32) | (uint64_t)imm_lo;
  if (uoff & 3ull) return 0;
  uint64_t base_b = (uint64_t)getpc_next * 4ull;
  uint64_t dst_b = is_sub ? (base_b - uoff) : (base_b + uoff);
  if (dst_b >= (uint64_t)nwords * 4ull || (dst_b & 3ull)) return 0;
  *out_to = (uint32_t)(dst_b / 4ull);
  return 1;
}

typedef struct {
  ScanOp *ops;
  uint32_t nops;
  ScanBlock *blocks;
  int nblocks;
  int decode_errors;
  int linear_fallback;
  int oom;
  int precision_loss;
  int8_t spill_slot[VR_MAX];
  int nspill;
} Cfg;

static void freeCfg(Cfg *g) {
  if (g->blocks) {
    for (int b = 0; b < g->nblocks; b++) free(g->blocks[b].prev);
    free(g->blocks);
  }
  free(g->ops);
  memset(g, 0, sizeof *g);
}

static int buildCfg(const uint32_t *code, uint32_t nwords, Cfg *g) {
  memset(g, 0, sizeof *g);
  memset(g->spill_slot, -1, sizeof g->spill_slot);
  if (!nwords) return 0;
  uint8_t *mark = calloc(nwords + 1, 1);
  uint32_t *todo = malloc((size_t)(nwords + 1) * sizeof(uint32_t));
  uint32_t *farTo = calloc(nwords + 1, sizeof(uint32_t));
  uint8_t *farOk = calloc(nwords + 1, 1);
  int *blockAt = malloc((size_t)(nwords + 1) * sizeof(int));
  if (!mark || !todo || !farTo || !farOk || !blockAt) {
    g->oom = 1;
    free(mark); free(todo); free(farTo); free(farOk); free(blockAt);
    return 0;
  }

  uint32_t top = 0;
  todo[top++] = 0;
  mark[0] = 2;
  Inst ins;
  while (top) {
    uint32_t w = todo[--top];
    Inst hist[8]; uint32_t hpc[8]; int hn = 0;
    while (w < nwords && !(mark[w] & 1)) {
      if (mark[w] & 2) hn = 0;
      if (!instDecode(code + w, nwords - w, &ins)) {
        g->decode_errors++;
        break;
      }
      mark[w] |= 1;
      uint32_t next = w + ins.words;
      if (isSetpcOp(&ins)) {
        uint32_t to = 0;
        if (resolveFarJumpLocal(hist, hpc, hn, &ins, nwords, &to)) {
          farTo[w] = to;
          farOk[w] = 1;
          if (!(mark[to] & 1)) todo[top++] = to;
          mark[to] |= 2;
        } else {
          g->linear_fallback = 1;
        }
        break;
      }
      if (isBranchOp(&ins)) {
        int64_t to = (int64_t)next + (int16_t)(ins.bits & 0xffffu);
        if (to >= 0 && (uint64_t)to < nwords) {
          if (!mark[to]) todo[top++] = (uint32_t)to;
          mark[to] |= 2;
        }
        if (!endsBlockOp(&ins) && next < nwords) mark[next] |= 2;
        hn = 0;
      } else {
        if (hn < 8) { hist[hn] = ins; hpc[hn] = w; hn++; }
        else { memmove(hist, hist + 1, 7 * sizeof(Inst)); memmove(hpc, hpc + 1, 7 * sizeof(uint32_t)); hist[7] = ins; hpc[7] = w; }
      }
      if (endsBlockOp(&ins)) break;
      w = next;
    }
  }

  if (g->linear_fallback) {
    uint32_t w = 0;
    while (w < nwords) {
      if (mark[w] & 1) {
        instDecode(code + w, nwords - w, &ins);
        w += ins.words;
        continue;
      }
      if (instDecode(code + w, nwords - w, &ins)) {
        if (w == 0 || !(mark[w - 1] & 1)) mark[w] |= 2;
        mark[w] |= 1;
        w += ins.words;
      } else {
        w++;
      }
    }
  }

  uint32_t nops = 0;
  int nblocks = 0;
  for (uint32_t w = 0; w < nwords; w++) {
    if (mark[w] & 1) {
      if (mark[w] & 2) nblocks++;
      nops++;
    }
  }
  if (!nops || !nblocks) {
    free(mark); free(todo); free(farTo); free(farOk); free(blockAt);
    return 0;
  }

  g->ops = calloc(nops, sizeof(ScanOp));
  g->blocks = calloc((size_t)nblocks, sizeof(ScanBlock));
  if (!g->ops || !g->blocks) {
    g->oom = 1;
    freeCfg(g);
    free(mark); free(todo); free(farTo); free(farOk); free(blockAt);
    return 0;
  }
  for (uint32_t w = 0; w <= nwords; w++) blockAt[w] = -1;

  int b = -1;
  uint32_t oi = 0;
  for (uint32_t w = 0; w < nwords; w++) {
    if (!(mark[w] & 1)) continue;
    if (mark[w] & 2) {
      b++;
      g->blocks[b].first = oi;
      blockAt[w] = b;
    }
    ScanOp *o = &g->ops[oi++];
    o->pc_words = w;
    o->block = b;
    instDecode(code + w, nwords - w, &o->inst);
    analyzeOp(o);
    if (o->overflow_flag) g->precision_loss = 1;
    if (o->copy_kind == COPY_V_WRITELANE) {
      if (o->copy_lane >= 0) {
        if (g->spill_slot[o->copy_dst] < 0) {
          if (g->nspill < MAX_SPILL_V) g->spill_slot[o->copy_dst] = (int8_t)(g->nspill++);
          else g->precision_loss = 1;
        }
      } else {
        g->precision_loss = 1;
      }
    } else if (o->copy_kind == COPY_V_READLANE && o->copy_lane >= 0 && o->copy_s0 >= 256 && o->copy_s0 < 512) {
      uint8_t vr = (uint8_t)(o->copy_s0 - 256);
      if (g->spill_slot[vr] < 0) {
        if (g->nspill < MAX_SPILL_V) g->spill_slot[vr] = (int8_t)(g->nspill++);
        else g->precision_loss = 1;
      }
    }
    g->blocks[b].count++;
  }
  g->nops = oi;
  g->nblocks = b + 1;

  for (int bi = 0; bi < g->nblocks; bi++) {
    ScanBlock *blk = &g->blocks[bi];
    const ScanOp *last = &g->ops[blk->first + blk->count - 1];
    uint32_t next = last->pc_words + last->inst.words;
    if (isSetpcOp(&last->inst)) {
      if (farOk[last->pc_words] && blockAt[farTo[last->pc_words]] >= 0)
        blk->next[blk->nnext++] = blockAt[farTo[last->pc_words]];
    } else if (isBranchOp(&last->inst)) {
      int64_t to = (int64_t)next + (int16_t)(last->inst.bits & 0xffffu);
      if (to >= 0 && (uint64_t)to < nwords && blockAt[to] >= 0)
        blk->next[blk->nnext++] = blockAt[to];
    }
    if (!endsBlockOp(&last->inst) && next < nwords && blockAt[next] >= 0)
      blk->next[blk->nnext++] = blockAt[next];
    if (blk->nnext == 2 && blk->next[0] == blk->next[1]) blk->nnext = 1;
  }
  for (int bi = 0; bi < g->nblocks; bi++) {
    for (int s = 0; s < g->blocks[bi].nnext; s++) {
      ScanBlock *t = &g->blocks[g->blocks[bi].next[s]];
      int *np = realloc(t->prev, (size_t)(t->nprev + 1) * sizeof(int));
      if (!np) {
        g->oom = 1;
        freeCfg(g);
        free(mark); free(todo); free(farTo); free(farOk); free(blockAt);
        return 0;
      }
      t->prev = np;
      t->prev[t->nprev++] = bi;
    }
  }

  free(mark); free(todo); free(farTo); free(farOk); free(blockAt);
  return 1;
}

// Findings & stats
typedef struct {
  char shader_key[65];
  char source_set[32];
  uint32_t stage;
  uint8_t dword_mask;
  uint32_t use_pc;
  char use_op[48];
  int use_kind;
  int finding_class; // CLASS_CONFIRMED / CLASS_UNRESOLVED_CORRELATED / CLASS_MAY_OVERWRITTEN_REUSE
  uint32_t origin_pc;
  char origin_op[48];
  uint8_t via_alias_load;
  uint8_t is_must;
  uint8_t is_live_mimg;
  uint8_t nont_overwrite;
} Finding;

typedef struct {
  char label[40];
  uint64_t count;
} MagicBucket;

typedef struct {
  Finding *items;
  size_t count, cap;
  Finding *may_reuse_items;
  size_t may_reuse_count, may_reuse_cap;

  MagicBucket reject_magics[MAX_MAGIC_BUCKETS];
  int nreject_magics;
  uint64_t reject_magics_other;

  uint64_t total_files;
  uint64_t unique_blobs;
  uint64_t open_ok;
  uint64_t open_err;
  uint64_t io_errors;
  uint64_t oom_errors;
  uint64_t skipped_nonregular;
  uint64_t precision_losses;
  uint64_t decode_err_shaders;
  uint64_t linear_fallback_shaders;
  uint64_t shaders_with_mimg;
  uint64_t shaders_without_mimg;
  uint64_t total_mimg_ops;
  uint64_t r128_mimg_ops;
  uint64_t bvh_mimg_ops;
  uint64_t indirect_sgpr_with_mimg;
  uint64_t alias_loads_matched;
  uint64_t no_mimg_sloadx8_shaders;
  uint64_t shaders_w03_confirmed;
  uint64_t w03_confirmed_sites;
  uint64_t shaders_w47_confirmed;
  uint64_t w47_confirmed_sites;
  uint64_t shaders_w47_unresolved_corr;
  uint64_t w47_unresolved_corr_sites;
  uint64_t shaders_w47_waterfall;
  uint64_t w47_waterfall_sites;
  uint64_t shaders_w47_may_reuse;
  uint64_t w47_may_reuse_sites;
} ScanStats;

static void recordRejectMagic(ScanStats *st, const uint8_t *buf, size_t len, const char *why) {
  char lbl[40];
  if (len >= 4 && memcmp(buf, "DXBC", 4) == 0) {
    if (why && strstr(why, "no native program")) snprintf(lbl, sizeof lbl, "DXBC(no-XBCH/DXIL-only)");
    else snprintf(lbl, sizeof lbl, "DXBC(gpuOpen-err)");
  } else if (len >= 4) {
    int printable = 1;
    for (int k = 0; k < 4; k++) if (buf[k] < 0x20 || buf[k] > 0x7e) printable = 0;
    if (printable) snprintf(lbl, sizeof lbl, "ascii:'%c%c%c%c'", buf[0], buf[1], buf[2], buf[3]);
    else snprintf(lbl, sizeof lbl, "hex:%02x%02x%02x%02x", buf[0], buf[1], buf[2], buf[3]);
  } else {
    snprintf(lbl, sizeof lbl, "short(%zuB)", len);
  }
  for (int i = 0; i < st->nreject_magics; i++) {
    if (!strcmp(st->reject_magics[i].label, lbl)) { st->reject_magics[i].count++; return; }
  }
  if (st->nreject_magics < MAX_MAGIC_BUCKETS) {
    snprintf(st->reject_magics[st->nreject_magics].label, sizeof st->reject_magics[0].label, "%s", lbl);
    st->reject_magics[st->nreject_magics].count = 1;
    st->nreject_magics++;
  } else {
    st->reject_magics_other++;
  }
}

static void addFindingTo(Finding **arr, size_t *cnt, size_t *cap, const Finding *f, ScanStats *st) {
  if (*cnt == *cap) {
    size_t nc = *cap ? (*cap * 2) : 64;
    Finding *na = realloc(*arr, nc * sizeof(Finding));
    if (!na) { st->oom_errors++; return; }
    *arr = na;
    *cap = nc;
  }
  (*arr)[(*cnt)++] = *f;
}

static uint64_t mix64(uint64_t x) {
  x ^= x >> 30; x *= 0xbf58476d1ce4e5b9ull;
  x ^= x >> 27; x *= 0x94d049bb133111ebull;
  return x ^ (x >> 31);
}

typedef struct {
  uint64_t val_id[SR_MAX];
  uint64_t ptr_root[SR_MAX];
  int64_t ptr_delta[SR_MAX];
  uint8_t ptr_valid[SR_MAX];
} ValState;

typedef struct {
  uint8_t is_buf;
  uint64_t base_id;
  uint64_t soff_id;
  int64_t w0_byte_off;
} TDescSlot;

typedef struct {
  uint8_t s[SR_MAX];
  uint8_t v[VR_MAX];
  uint8_t vl[MAX_SPILL_V][LANE_MAX];
} Demand;

typedef struct {
  uint8_t s_may[SR_MAX], s_must[SR_MAX], s_nont[SR_MAX];
  uint32_t s_orig[SR_MAX];
  uint8_t s_alias[SR_MAX];
  uint8_t v_may[VR_MAX], v_must[VR_MAX], v_nont[VR_MAX];
  uint32_t v_orig[VR_MAX];
  uint8_t v_alias[VR_MAX];
  uint8_t vl_may[MAX_SPILL_V][LANE_MAX], vl_must[MAX_SPILL_V][LANE_MAX], vl_nont[MAX_SPILL_V][LANE_MAX];
  uint32_t vl_orig[MAX_SPILL_V][LANE_MAX];
  uint8_t vl_alias[MAX_SPILL_V][LANE_MAX];
} TaintState;

static void stepValState(const ScanOp *o, uint32_t oi, ValState *vs) {
  if (o->copy_kind == COPY_S_MOV32) {
    uint8_t d = o->copy_dst;
    if (o->copy_s0 < SR_MAX) {
      vs->val_id[d] = vs->val_id[o->copy_s0];
      vs->ptr_root[d] = vs->ptr_root[o->copy_s0];
      vs->ptr_delta[d] = vs->ptr_delta[o->copy_s0];
      vs->ptr_valid[d] = vs->ptr_valid[o->copy_s0];
    } else {
      vs->val_id[d] = mix64(((uint64_t)oi << 16) | d | 0x100000000ull);
      vs->ptr_valid[d] = 0;
    }
    return;
  }
  if (o->copy_kind == COPY_S_MOV64) {
    uint8_t d = o->copy_dst;
    for (int k = 0; k < 2; k++) {
      if (d + k >= SR_MAX) continue;
      if (o->copy_s0 < SR_MAX && o->copy_s0 + k < SR_MAX) {
        vs->val_id[d + k] = vs->val_id[o->copy_s0 + k];
        vs->ptr_root[d + k] = vs->ptr_root[o->copy_s0 + k];
        vs->ptr_delta[d + k] = vs->ptr_delta[o->copy_s0 + k];
        vs->ptr_valid[d + k] = vs->ptr_valid[o->copy_s0 + k];
      } else {
        vs->val_id[d + k] = mix64(((uint64_t)oi << 16) | (uint64_t)(d + k) | 0x100000000ull);
        vs->ptr_valid[d + k] = 0;
      }
    }
    return;
  }
  if (o->is_sadd_imm == 1 && o->sadd_src < SR_MAX && o->sadd_dst < SR_MAX) {
    uint8_t d = o->sadd_dst, s = o->sadd_src;
    uint64_t root = vs->ptr_valid[s] ? vs->ptr_root[s] : vs->val_id[s];
    int64_t delta = (vs->ptr_valid[s] ? vs->ptr_delta[s] : 0) + (int64_t)(int32_t)o->sadd_imm;
    vs->val_id[d] = mix64(((uint64_t)oi << 16) | d | 0x100000000ull);
    vs->ptr_root[d] = root;
    vs->ptr_delta[d] = delta;
    vs->ptr_valid[d] = 1;
    return;
  }
  if (o->is_sadd_imm == 2 && o->sadd_src < SR_MAX && o->sadd_dst < SR_MAX && o->sadd_imm == 0) {
    uint8_t d = o->sadd_dst, s = o->sadd_src;
    uint64_t root = vs->ptr_valid[s] ? vs->ptr_root[s] : vs->val_id[s];
    vs->val_id[d] = mix64(((uint64_t)oi << 16) | d | 0x100000000ull);
    vs->ptr_root[d] = root;
    vs->ptr_delta[d] = 0;
    vs->ptr_valid[d] = 1;
    return;
  }
  for (uint8_t k = 0; k < o->nsdef; k++) {
    uint8_t d = o->sdef[k];
    if (d < SR_MAX) {
      vs->val_id[d] = mix64(((uint64_t)oi << 16) | d | 0x100000000ull);
      vs->ptr_valid[d] = 0;
    }
  }
}

static void smemAddrTuple(const ScanOp *o, const ValState *vs, uint64_t *out_base_id, uint64_t *out_soff_id, int64_t *out_off) {
  int is_buf = (o->is_smem_load == 2);
  uint8_t b = o->smem_base;
  int64_t eff_off = (int64_t)o->smem_off;
  uint64_t bid = 0;
  if (!is_buf && b + 1 < SR_MAX) {
    uint64_t lo_root = vs->ptr_valid[b] ? vs->ptr_root[b] : vs->val_id[b];
    uint64_t hi_root = vs->ptr_valid[b + 1] ? vs->ptr_root[b + 1] : vs->val_id[b + 1];
    if (vs->ptr_valid[b]) eff_off += vs->ptr_delta[b];
    bid = mix64(lo_root ^ mix64(hi_root + 0x9e3779b97f4a7c15ull));
  } else {
    for (unsigned k = 0; k < 4u && b + k < SR_MAX; k++)
      bid = mix64(bid ^ (vs->val_id[b + k] + 0x9e3779b97f4a7c15ull * (k + 1)));
  }
  uint64_t sid = (o->smem_soff == SR_NULL || o->smem_soff >= SR_MAX) ? 0ull : vs->val_id[o->smem_soff];
  *out_base_id = bid;
  *out_soff_id = sid;
  *out_off = eff_off;
}

static void stepTaintOp(const Cfg *g, const ScanOp *o, uint32_t oi,
                        const uint8_t *op_seed_mask, const uint8_t *op_alias_mask, const uint8_t *op_vseed_mask,
                        TaintState *ts) {
  if (o->copy_kind == COPY_S_MOV32) {
    uint8_t d = o->copy_dst;
    if (o->copy_s0 < SR_MAX) {
      ts->s_may[d] = ts->s_may[o->copy_s0];
      ts->s_must[d] = ts->s_must[o->copy_s0];
      ts->s_nont[d] = ts->s_nont[o->copy_s0];
      ts->s_orig[d] = ts->s_orig[o->copy_s0];
      ts->s_alias[d] = ts->s_alias[o->copy_s0];
    } else {
      ts->s_may[d] = ts->s_must[d] = 0; ts->s_nont[d] = 1; ts->s_orig[d] = 0; ts->s_alias[d] = 0;
    }
  } else if (o->copy_kind == COPY_S_MOV64) {
    uint8_t d = o->copy_dst;
    uint8_t ma0 = (o->copy_s0 < SR_MAX) ? ts->s_may[o->copy_s0] : 0;
    uint8_t ma1 = (o->copy_s0 + 1 < SR_MAX) ? ts->s_may[o->copy_s0 + 1] : 0;
    uint8_t mu0 = (o->copy_s0 < SR_MAX) ? ts->s_must[o->copy_s0] : 0;
    uint8_t mu1 = (o->copy_s0 + 1 < SR_MAX) ? ts->s_must[o->copy_s0 + 1] : 0;
    uint8_t nt0 = (o->copy_s0 < SR_MAX) ? ts->s_nont[o->copy_s0] : 1;
    uint8_t nt1 = (o->copy_s0 + 1 < SR_MAX) ? ts->s_nont[o->copy_s0 + 1] : 1;
    uint32_t p0 = (o->copy_s0 < SR_MAX) ? ts->s_orig[o->copy_s0] : 0;
    uint32_t p1 = (o->copy_s0 + 1 < SR_MAX) ? ts->s_orig[o->copy_s0 + 1] : 0;
    uint8_t a0 = (o->copy_s0 < SR_MAX) ? ts->s_alias[o->copy_s0] : 0;
    uint8_t a1 = (o->copy_s0 + 1 < SR_MAX) ? ts->s_alias[o->copy_s0 + 1] : 0;
    ts->s_may[d] = ma0; ts->s_must[d] = mu0; ts->s_nont[d] = nt0; ts->s_orig[d] = p0; ts->s_alias[d] = a0;
    if (d + 1 < SR_MAX) { ts->s_may[d + 1] = ma1; ts->s_must[d + 1] = mu1; ts->s_nont[d + 1] = nt1; ts->s_orig[d + 1] = p1; ts->s_alias[d + 1] = a1; }
  } else if (o->copy_kind == COPY_S_CMOV32 || o->copy_kind == COPY_S_CMOV64) {
    uint8_t d = o->copy_dst;
    int nw = (o->copy_kind == COPY_S_CMOV64) ? 2 : 1;
    for (int q = 0; q < nw; q++) {
      if (d + q >= SR_MAX) continue;
      uint8_t sm = (o->copy_s0 + q < SR_MAX) ? ts->s_may[o->copy_s0 + q] : 0;
      uint8_t smu = (o->copy_s0 + q < SR_MAX) ? ts->s_must[o->copy_s0 + q] : 0;
      uint8_t snt = (o->copy_s0 + q < SR_MAX) ? ts->s_nont[o->copy_s0 + q] : 1;
      ts->s_may[d + q] |= sm;
      ts->s_must[d + q] &= smu;
      ts->s_nont[d + q] |= snt;
      if (!ts->s_orig[d + q] && sm) ts->s_orig[d + q] = ts->s_orig[o->copy_s0 + q];
      if (sm) ts->s_alias[d + q] |= ts->s_alias[o->copy_s0 + q];
    }
  } else if (o->copy_kind == COPY_S_CSELECT32 || o->copy_kind == COPY_S_CSELECT64) {
    uint8_t d = o->copy_dst;
    int nw = (o->copy_kind == COPY_S_CSELECT64) ? 2 : 1;
    for (int q = 0; q < nw; q++) {
      if (d + q >= SR_MAX) continue;
      uint8_t m0 = (o->copy_s0 + q < SR_MAX) ? ts->s_may[o->copy_s0 + q] : 0;
      uint8_t m1 = (o->copy_s1 + q < SR_MAX) ? ts->s_may[o->copy_s1 + q] : 0;
      uint8_t u0 = (o->copy_s0 + q < SR_MAX) ? ts->s_must[o->copy_s0 + q] : 0;
      uint8_t u1 = (o->copy_s1 + q < SR_MAX) ? ts->s_must[o->copy_s1 + q] : 0;
      uint8_t n0 = (o->copy_s0 + q < SR_MAX) ? ts->s_nont[o->copy_s0 + q] : 1;
      uint8_t n1 = (o->copy_s1 + q < SR_MAX) ? ts->s_nont[o->copy_s1 + q] : 1;
      uint32_t op_o = (m0 ? ts->s_orig[o->copy_s0 + q] : (m1 ? ts->s_orig[o->copy_s1 + q] : 0));
      uint8_t al = (m0 ? ts->s_alias[o->copy_s0 + q] : 0) | (m1 ? ts->s_alias[o->copy_s1 + q] : 0);
      ts->s_may[d + q] = m0 | m1;
      ts->s_must[d + q] = u0 & u1;
      ts->s_nont[d + q] = n0 | n1;
      ts->s_orig[d + q] = op_o;
      ts->s_alias[d + q] = al;
    }
  } else if (o->copy_kind == COPY_V_MOV32) {
    uint8_t d = o->copy_dst;
    uint8_t ma = 0, mu = 0, nt = 1, al = 0; uint32_t op_o = 0;
    if (o->copy_s0 < SR_MAX) { ma = ts->s_may[o->copy_s0]; mu = ts->s_must[o->copy_s0]; nt = ts->s_nont[o->copy_s0]; op_o = ts->s_orig[o->copy_s0]; al = ts->s_alias[o->copy_s0]; }
    else if (o->copy_s0 >= 256 && o->copy_s0 < 512) { ma = ts->v_may[o->copy_s0 - 256]; mu = ts->v_must[o->copy_s0 - 256]; nt = ts->v_nont[o->copy_s0 - 256]; op_o = ts->v_orig[o->copy_s0 - 256]; al = ts->v_alias[o->copy_s0 - 256]; }
    ts->v_may[d] = ma; ts->v_must[d] = mu; ts->v_nont[d] = nt; ts->v_orig[d] = op_o; ts->v_alias[d] = al;
    int sp = g->spill_slot[d];
    if (sp >= 0) { memset(ts->vl_may[sp], 0, LANE_MAX); memset(ts->vl_must[sp], 0, LANE_MAX); memset(ts->vl_nont[sp], 0, LANE_MAX); }
  } else if (o->copy_kind == COPY_V_RFL32) {
    uint8_t d = o->copy_dst;
    uint8_t ma = 0, mu = 0, nt = 1, al = 0; uint32_t op_o = 0;
    if (o->copy_s0 < SR_MAX) { ma = ts->s_may[o->copy_s0]; mu = ts->s_must[o->copy_s0]; nt = ts->s_nont[o->copy_s0]; op_o = ts->s_orig[o->copy_s0]; al = ts->s_alias[o->copy_s0]; }
    else if (o->copy_s0 >= 256 && o->copy_s0 < 512) { ma = ts->v_may[o->copy_s0 - 256]; mu = ts->v_must[o->copy_s0 - 256]; nt = ts->v_nont[o->copy_s0 - 256]; op_o = ts->v_orig[o->copy_s0 - 256]; al = ts->v_alias[o->copy_s0 - 256]; }
    ts->s_may[d] = ma; ts->s_must[d] = mu; ts->s_nont[d] = nt; ts->s_orig[d] = op_o; ts->s_alias[d] = al;
  } else if (o->copy_kind == COPY_V_WRITELANE) {
    uint8_t d = o->copy_dst;
    uint8_t ma = 0, mu = 0, nt = 1, al = 0; uint32_t op_o = 0;
    if (o->copy_s0 < SR_MAX) { ma = ts->s_may[o->copy_s0]; mu = ts->s_must[o->copy_s0]; nt = ts->s_nont[o->copy_s0]; op_o = ts->s_orig[o->copy_s0]; al = ts->s_alias[o->copy_s0]; }
    else if (o->copy_s0 >= 256 && o->copy_s0 < 512) { ma = ts->v_may[o->copy_s0 - 256]; mu = ts->v_must[o->copy_s0 - 256]; nt = ts->v_nont[o->copy_s0 - 256]; op_o = ts->v_orig[o->copy_s0 - 256]; al = ts->v_alias[o->copy_s0 - 256]; }
    int sp = g->spill_slot[d];
    if (o->copy_lane >= 0 && sp >= 0) {
      ts->vl_may[sp][o->copy_lane] = ma;
      ts->vl_must[sp][o->copy_lane] = mu;
      ts->vl_nont[sp][o->copy_lane] = nt;
      ts->vl_orig[sp][o->copy_lane] = op_o;
      ts->vl_alias[sp][o->copy_lane] = al;
    } else if (ma) {
      ts->v_may[d] |= ma;
      ts->v_nont[d] |= nt;
      if (!ts->v_orig[d]) ts->v_orig[d] = op_o;
      ts->v_alias[d] |= al;
    }
  } else if (o->copy_kind == COPY_V_READLANE) {
    uint8_t d = o->copy_dst;
    uint8_t ma = 0, mu = 0, nt = 0, al = 0; uint32_t op_o = 0;
    if (o->copy_s0 < SR_MAX) { ma = ts->s_may[o->copy_s0]; mu = ts->s_must[o->copy_s0]; nt = ts->s_nont[o->copy_s0]; op_o = ts->s_orig[o->copy_s0]; al = ts->s_alias[o->copy_s0]; }
    else if (o->copy_s0 >= 256 && o->copy_s0 < 512) {
      uint8_t vr = (uint8_t)(o->copy_s0 - 256);
      ma = ts->v_may[vr]; mu = ts->v_must[vr]; nt = ts->v_nont[vr]; op_o = ts->v_orig[vr]; al = ts->v_alias[vr];
      int sp = g->spill_slot[vr];
      if (sp >= 0) {
        if (o->copy_lane >= 0) {
          ma |= ts->vl_may[sp][o->copy_lane];
          mu |= ts->vl_must[sp][o->copy_lane];
          nt |= ts->vl_nont[sp][o->copy_lane];
          if (!op_o && ts->vl_may[sp][o->copy_lane]) op_o = ts->vl_orig[sp][o->copy_lane];
          if (ts->vl_may[sp][o->copy_lane]) al |= ts->vl_alias[sp][o->copy_lane];
        } else {
          for (int l = 0; l < LANE_MAX; l++) {
            if (ts->vl_may[sp][l]) {
              ma |= ts->vl_may[sp][l];
              if (!op_o) op_o = ts->vl_orig[sp][l];
              al |= ts->vl_alias[sp][l];
            }
            nt |= ts->vl_nont[sp][l];
          }
        }
      }
    } else {
      nt = 1;
    }
    ts->s_may[d] = ma; ts->s_must[d] = mu; ts->s_nont[d] = nt; ts->s_orig[d] = op_o; ts->s_alias[d] = al;
  } else {
    for (uint8_t j = 0; j < o->nsdef; j++) {
      uint8_t r = o->sdef[j];
      uint8_t direct = op_seed_mask[oi * MAX_SDEF + j];
      uint8_t alias = op_alias_mask[oi * MAX_SDEF + j];
      uint8_t m = direct | alias;
      ts->s_may[r] = m;
      ts->s_must[r] = m;
      ts->s_nont[r] = (m == 0) ? 1u : 0u;
      ts->s_orig[r] = m ? (oi + 1u) : 0u;
      ts->s_alias[r] = (!direct && alias) ? 1u : 0u;
    }
    for (uint8_t j = 0; j < o->nvdef; j++) {
      uint8_t r = o->vdef[j];
      uint8_t m = op_vseed_mask[oi * MAX_VDEF + j];
      ts->v_may[r] = m;
      ts->v_must[r] = m;
      ts->v_nont[r] = (m == 0) ? 1u : 0u;
      ts->v_orig[r] = m ? (oi + 1u) : 0u;
      ts->v_alias[r] = 0;
      int sp = g->spill_slot[r];
      if (sp >= 0) { memset(ts->vl_may[sp], 0, LANE_MAX); memset(ts->vl_must[sp], 0, LANE_MAX); memset(ts->vl_nont[sp], 0, LANE_MAX); }
    }
  }
}

static const char *g_disasm_key = NULL;
static int g_capture_may_reuse = 0;

static void dumpDisasm(const Cfg *g, const char key[65], uint32_t stage) {
  printf("=== DISASM %s (%s, %u ops, %d blocks) ===\n", key, stageName(stage), g->nops, g->nblocks);
  for (uint32_t oi = 0; oi < g->nops; oi++) {
    const ScanOp *o = &g->ops[oi];
    const Inst *i = &o->inst;
    printf("  B%-3d 0x%04x: %-28s", o->block, o->pc_words * 4u, i->row->name);
    if (o->is_smem_load) {
      printf(" s[%u:%u], base=s[%u:%u], soff=%u, off=0x%x",
             o->smem_dst, o->smem_dst + o->smem_cnt - 1, o->smem_base,
             o->smem_base + (o->is_smem_load == 2 ? 3 : 1), o->smem_soff, o->smem_off);
    } else if (o->is_img_op) {
      printf(" rs=s[%u:%u] r128=%u vaddr=v%u vdata=v%u",
             o->img_rs, o->img_rs + (o->img_r128 ? 3 : 7), o->img_r128,
             instField(i, 32, 8), instField(i, 40, 8));
    } else {
      if (o->nsdef) { printf(" def_s={"); for (uint8_t k = 0; k < o->nsdef; k++) printf("%s%u", k ? "," : "", o->sdef[k]); printf("}"); }
      if (o->nvdef) { printf(" def_v={"); for (uint8_t k = 0; k < o->nvdef; k++) printf("%s%u", k ? "," : "", o->vdef[k]); printf("}"); }
      if (o->nsread) { printf(" use_s={"); for (uint8_t k = 0; k < o->nsread; k++) printf("%s%u", k ? "," : "", o->sread[k].reg); printf("}"); }
      if (o->nvread) { printf(" use_v={"); for (uint8_t k = 0; k < o->nvread; k++) printf("%s%u", k ? "," : "", o->vread[k].reg); printf("}"); }
      if (i->hasLiteral) printf(" lit=0x%08x", i->literal);
    }
    printf("\n");
  }
}

static void scanProgram(const gpuProgram *p, const char key[65], const char *source_set, ScanStats *st) {
  if (g_disasm_key && strncmp(key, g_disasm_key, strlen(g_disasm_key)) != 0) return;
  Cfg g;
  if (!buildCfg(p->code, p->words, &g)) {
    if (g.oom) st->oom_errors++;
    else st->decode_err_shaders++;
    return;
  }
  if (g_disasm_key) dumpDisasm(&g, key, p->stage);
  if (g.decode_errors) st->decode_err_shaders++;
  if (g.linear_fallback) st->linear_fallback_shaders++;
  if (g.precision_loss) st->precision_losses++;

  uint32_t mimg_cnt = 0;
  int has_sloadx8 = 0, has_indirect_sread = 0;
  for (uint32_t oi = 0; oi < g.nops; oi++) {
    const ScanOp *o = &g.ops[oi];
    if (o->inst.row->enc == E_MIMG) {
      if (strncmp(o->inst.row->name, "image_bvh", 9) == 0) st->bvh_mimg_ops++;
      else {
        mimg_cnt++;
        st->total_mimg_ops++;
        if (o->img_r128) st->r128_mimg_ops++;
      }
    }
    if (o->is_smem_load && o->smem_cnt >= 8) has_sloadx8 = 1;
    if (o->is_indirect_sread) has_indirect_sread = 1;
  }
  if (!mimg_cnt) {
    st->shaders_without_mimg++;
    if (has_sloadx8) st->no_mimg_sloadx8_shaders++;
    freeCfg(&g);
    return;
  }
  st->shaders_with_mimg++;
  if (has_indirect_sread) st->indirect_sgpr_with_mimg++;

  // Pass 1a: Backward demand from every non-BVH MIMG T# operand
  Demand *b_in = calloc((size_t)g.nblocks, sizeof(Demand));
  Demand *b_out = calloc((size_t)g.nblocks, sizeof(Demand));
  uint8_t *op_seed_mask = calloc((size_t)g.nops * MAX_SDEF, 1);
  uint8_t *op_vseed_mask = calloc((size_t)g.nops * MAX_VDEF, 1);
  if (!b_in || !b_out || !op_seed_mask || !op_vseed_mask) {
    st->oom_errors++;
    free(b_in); free(b_out); free(op_seed_mask); free(op_vseed_mask);
    freeCfg(&g);
    return;
  }
  uint8_t entry_seed[SR_MAX] = {0};

  int converged_1a = 0;
  for (int iter = 0; iter < 128; iter++) {
    int changed = 0;
    for (int bi = g.nblocks - 1; bi >= 0; bi--) {
      const ScanBlock *blk = &g.blocks[bi];
      Demand d;
      memset(&d, 0, sizeof d);
      for (int s = 0; s < blk->nnext; s++) {
        const Demand *succ = &b_in[blk->next[s]];
        for (int r = 0; r < SR_MAX; r++) d.s[r] |= succ->s[r];
        for (int r = 0; r < VR_MAX; r++) d.v[r] |= succ->v[r];
        for (int sp = 0; sp < g.nspill; sp++)
          for (int l = 0; l < LANE_MAX; l++) d.vl[sp][l] |= succ->vl[sp][l];
      }
      b_out[bi] = d;

      for (int k = (int)blk->count - 1; k >= 0; k--) {
        uint32_t oi = blk->first + (uint32_t)k;
        const ScanOp *o = &g.ops[oi];
        if (o->copy_kind == COPY_S_MOV32) {
          uint8_t dm = d.s[o->copy_dst];
          d.s[o->copy_dst] = 0;
          if (dm && o->copy_s0 < SR_MAX) d.s[o->copy_s0] |= dm;
        } else if (o->copy_kind == COPY_S_MOV64) {
          uint8_t dm0 = d.s[o->copy_dst];
          uint8_t dm1 = (o->copy_dst + 1 < SR_MAX) ? d.s[o->copy_dst + 1] : 0;
          d.s[o->copy_dst] = 0;
          if (o->copy_dst + 1 < SR_MAX) d.s[o->copy_dst + 1] = 0;
          if (dm0 && o->copy_s0 < SR_MAX) d.s[o->copy_s0] |= dm0;
          if (dm1 && o->copy_s0 + 1 < SR_MAX) d.s[o->copy_s0 + 1] |= dm1;
        } else if (o->copy_kind == COPY_S_CMOV32 || o->copy_kind == COPY_S_CMOV64) {
          int nw = (o->copy_kind == COPY_S_CMOV64) ? 2 : 1;
          for (int q = 0; q < nw; q++) {
            if (o->copy_dst + q < SR_MAX && d.s[o->copy_dst + q] && o->copy_s0 + q < SR_MAX)
              d.s[o->copy_s0 + q] |= d.s[o->copy_dst + q];
          }
        } else if (o->copy_kind == COPY_S_CSELECT32 || o->copy_kind == COPY_S_CSELECT64) {
          int nw = (o->copy_kind == COPY_S_CSELECT64) ? 2 : 1;
          for (int q = 0; q < nw; q++) {
            if (o->copy_dst + q >= SR_MAX) continue;
            uint8_t dm = d.s[o->copy_dst + q];
            d.s[o->copy_dst + q] = 0;
            if (dm) {
              if (o->copy_s0 + q < SR_MAX) d.s[o->copy_s0 + q] |= dm;
              if (o->copy_s1 + q < SR_MAX) d.s[o->copy_s1 + q] |= dm;
            }
          }
        } else if (o->copy_kind == COPY_V_MOV32) {
          uint8_t dm = d.v[o->copy_dst];
          int sp = g.spill_slot[o->copy_dst];
          if (sp >= 0) {
            for (int l = 0; l < LANE_MAX; l++) { dm |= d.vl[sp][l]; d.vl[sp][l] = 0; }
          }
          d.v[o->copy_dst] = 0;
          if (dm) {
            if (o->copy_s0 < SR_MAX) d.s[o->copy_s0] |= dm;
            else if (o->copy_s0 >= 256 && o->copy_s0 < 512) d.v[o->copy_s0 - 256] |= dm;
          }
        } else if (o->copy_kind == COPY_V_RFL32) {
          uint8_t dm = d.s[o->copy_dst];
          d.s[o->copy_dst] = 0;
          if (dm) {
            if (o->copy_s0 < SR_MAX) d.s[o->copy_s0] |= dm;
            else if (o->copy_s0 >= 256 && o->copy_s0 < 512) d.v[o->copy_s0 - 256] |= dm;
          }
        } else if (o->copy_kind == COPY_V_WRITELANE) {
          uint8_t dm = d.v[o->copy_dst];
          int sp = g.spill_slot[o->copy_dst];
          if (sp >= 0) {
            if (o->copy_lane >= 0) { dm |= d.vl[sp][o->copy_lane]; d.vl[sp][o->copy_lane] = 0; }
            else { for (int l = 0; l < LANE_MAX; l++) dm |= d.vl[sp][l]; }
          }
          if (dm) {
            if (o->copy_s0 < SR_MAX) d.s[o->copy_s0] |= dm;
            else if (o->copy_s0 >= 256 && o->copy_s0 < 512) d.v[o->copy_s0 - 256] |= dm;
          }
        } else if (o->copy_kind == COPY_V_READLANE) {
          uint8_t dm = d.s[o->copy_dst];
          d.s[o->copy_dst] = 0;
          if (dm) {
            if (o->copy_s0 < SR_MAX) d.s[o->copy_s0] |= dm;
            else if (o->copy_s0 >= 256 && o->copy_s0 < 512) {
              uint8_t vr = (uint8_t)(o->copy_s0 - 256);
              int sp = g.spill_slot[vr];
              if (o->copy_lane >= 0 && sp >= 0) d.vl[sp][o->copy_lane] |= dm;
              else d.v[vr] |= dm;
            }
          }
        } else {
          for (uint8_t j = 0; j < o->nsdef; j++) {
            uint8_t r = o->sdef[j];
            if (d.s[r]) { op_seed_mask[oi * MAX_SDEF + j] |= d.s[r]; d.s[r] = 0; }
          }
          for (uint8_t j = 0; j < o->nvdef; j++) {
            uint8_t r = o->vdef[j];
            uint8_t dm = d.v[r];
            int sp = g.spill_slot[r];
            if (sp >= 0) { for (int l = 0; l < LANE_MAX; l++) { dm |= d.vl[sp][l]; d.vl[sp][l] = 0; } }
            d.v[r] = 0;
            if (dm) op_vseed_mask[oi * MAX_VDEF + j] |= dm;
          }
        }

        if (o->is_img_op) {
          unsigned tw = o->img_r128 ? 4u : 8u;
          for (unsigned w = 0; w < tw; w++)
            if (o->img_rs + w < SR_MAX) d.s[o->img_rs + w] |= (uint8_t)(1u << w);
        }
      }

      int diff = (memcmp(b_in[bi].s, d.s, SR_MAX) != 0 || memcmp(b_in[bi].v, d.v, VR_MAX) != 0);
      if (!diff && g.nspill > 0)
        diff = (memcmp(b_in[bi].vl, d.vl, (size_t)g.nspill * LANE_MAX) != 0);
      if (diff) { b_in[bi] = d; changed = 1; }
    }
    if (!changed) { converged_1a = 1; break; }
  }
  if (!converged_1a) st->precision_losses++;

  for (int r = 0; r < SR_MAX; r++) entry_seed[r] = b_in[0].s[r];
  free(b_in);

  // Pass 1b: Value numbering & T# memory slot alias matching
  ValState *vin = calloc((size_t)g.nblocks, sizeof(ValState));
  uint8_t *vvis = calloc((size_t)g.nblocks, 1);
  uint8_t *op_alias_mask = calloc((size_t)g.nops * MAX_SDEF, 1);
  if (!vin || !vvis || !op_alias_mask) {
    st->oom_errors++;
    free(vin); free(vvis); free(op_alias_mask);
    free(b_out); free(op_seed_mask); free(op_vseed_mask);
    freeCfg(&g);
    return;
  }
  for (int r = 0; r < SR_MAX; r++) vin[0].val_id[r] = mix64(0xfeedface00000000ull | (uint64_t)r);
  vvis[0] = 1;
  int converged_1b = 0;
  for (int iter = 0; iter < 64; iter++) {
    int chg = 0;
    for (int bi = 0; bi < g.nblocks; bi++) {
      if (!vvis[bi]) continue;
      ValState cur = vin[bi];
      const ScanBlock *blk = &g.blocks[bi];
      for (uint32_t k = 0; k < blk->count; k++) stepValState(&g.ops[blk->first + k], blk->first + k, &cur);
      for (int s = 0; s < blk->nnext; s++) {
        int nb = blk->next[s];
        if (!vvis[nb]) { vin[nb] = cur; vvis[nb] = 1; chg = 1; }
        else {
          for (int r = 0; r < SR_MAX; r++) {
            if (vin[nb].val_id[r] != cur.val_id[r]) {
              uint64_t phi = mix64(0xdeadbeef00000000ull | ((uint64_t)nb << 8) | (uint64_t)r);
              if (vin[nb].val_id[r] != phi) { vin[nb].val_id[r] = phi; vin[nb].ptr_valid[r] = 0; chg = 1; }
            }
          }
        }
      }
    }
    if (!chg) { converged_1b = 1; break; }
  }
  if (!converged_1b) st->precision_losses++;

  TDescSlot *slots = NULL;
  size_t nslots = 0, cslots = 0;
  for (int bi = 0; bi < g.nblocks; bi++) {
    if (!vvis[bi]) continue;
    ValState cur = vin[bi];
    const ScanBlock *blk = &g.blocks[bi];
    for (uint32_t k = 0; k < blk->count; k++) {
      uint32_t oi = blk->first + k;
      const ScanOp *o = &g.ops[oi];
      if (o->is_smem_load) {
        for (uint8_t j = 0; j < o->nsdef; j++) {
          uint8_t m = op_seed_mask[oi * MAX_SDEF + j];
          if (!m) continue;
          unsigned w = 0;
          while (w < 8 && !((m >> w) & 1u)) w++;
          uint64_t bid = 0, sid = 0; int64_t eff_off = 0;
          smemAddrTuple(o, &cur, &bid, &sid, &eff_off);
          int64_t w0_off = eff_off + (int64_t)j * 4 - (int64_t)w * 4;
          int dup = 0;
          for (size_t si = 0; si < nslots; si++) {
            if (slots[si].is_buf == o->is_smem_load && slots[si].base_id == bid &&
                slots[si].soff_id == sid && slots[si].w0_byte_off == w0_off) { dup = 1; break; }
          }
          if (!dup) {
            if (nslots == cslots) {
              size_t nc = cslots ? cslots * 2 : 16;
              TDescSlot *ns = realloc(slots, nc * sizeof(TDescSlot));
              if (!ns) { st->oom_errors++; break; }
              slots = ns; cslots = nc;
            }
            slots[nslots++] = (TDescSlot){.is_buf = o->is_smem_load, .base_id = bid, .soff_id = sid, .w0_byte_off = w0_off};
          }
          break;
        }
      }
      stepValState(o, oi, &cur);
    }
  }

  if (nslots > 0) {
    for (int bi = 0; bi < g.nblocks; bi++) {
      if (!vvis[bi]) continue;
      ValState cur = vin[bi];
      const ScanBlock *blk = &g.blocks[bi];
      for (uint32_t k = 0; k < blk->count; k++) {
        uint32_t oi = blk->first + k;
        const ScanOp *o = &g.ops[oi];
        if (o->is_smem_load) {
          uint64_t bid = 0, sid = 0; int64_t eff_off = 0;
          smemAddrTuple(o, &cur, &bid, &sid, &eff_off);
          for (size_t si = 0; si < nslots; si++) {
            if (slots[si].is_buf != o->is_smem_load || slots[si].base_id != bid || slots[si].soff_id != sid) continue;
            for (uint8_t j = 0; j < o->nsdef; j++) {
              int64_t dw_off = eff_off + (int64_t)j * 4 - slots[si].w0_byte_off;
              if (dw_off >= 0 && dw_off < 32 && (dw_off & 3) == 0) {
                uint8_t bit = (uint8_t)(1u << (dw_off / 4));
                if (!(op_seed_mask[oi * MAX_SDEF + j] & bit)) {
                  op_alias_mask[oi * MAX_SDEF + j] |= bit;
                  st->alias_loads_matched++;
                }
              }
            }
          }
        }
        stepValState(o, oi, &cur);
      }
    }
  }
  free(vin); free(vvis); free(slots);

  // Pass 2: Forward MAY + must + non-T#-overwrite taint propagation
  TaintState *tin = calloc((size_t)g.nblocks, sizeof(TaintState));
  uint8_t *tvis = calloc((size_t)g.nblocks, 1);
  if (!tin || !tvis) {
    st->oom_errors++;
    free(tin); free(tvis); free(b_out); free(op_seed_mask); free(op_vseed_mask); free(op_alias_mask);
    freeCfg(&g);
    return;
  }
  for (int r = 0; r < SR_MAX; r++) {
    if (entry_seed[r]) {
      tin[0].s_may[r] = tin[0].s_must[r] = entry_seed[r];
      tin[0].s_orig[r] = 0xffffffffu;
    }
  }
  tvis[0] = 1;

  int converged_2 = 0;
  for (int iter = 0; iter < 128; iter++) {
    int chg = 0;
    for (int bi = 0; bi < g.nblocks; bi++) {
      if (!tvis[bi]) continue;
      TaintState ts = tin[bi];
      const ScanBlock *blk = &g.blocks[bi];
      for (uint32_t k = 0; k < blk->count; k++)
        stepTaintOp(&g, &g.ops[blk->first + k], blk->first + k, op_seed_mask, op_alias_mask, op_vseed_mask, &ts);
      for (int s = 0; s < blk->nnext; s++) {
        int nb = blk->next[s];
        if (!tvis[nb]) {
          tin[nb] = ts;
          tvis[nb] = 1;
          chg = 1;
        } else {
          TaintState *dst = &tin[nb];
          for (int r = 0; r < SR_MAX; r++) {
            uint8_t nma = dst->s_may[r] | ts.s_may[r];
            uint8_t nmu = dst->s_must[r] & ts.s_must[r];
            uint8_t nnt = dst->s_nont[r] | ts.s_nont[r];
            if (nma != dst->s_may[r] || nmu != dst->s_must[r] || nnt != dst->s_nont[r]) {
              dst->s_may[r] = nma; dst->s_must[r] = nmu; dst->s_nont[r] = nnt; chg = 1;
            }
            if (!dst->s_orig[r] && ts.s_orig[r]) dst->s_orig[r] = ts.s_orig[r];
            dst->s_alias[r] |= ts.s_alias[r];
          }
          for (int r = 0; r < VR_MAX; r++) {
            uint8_t nma = dst->v_may[r] | ts.v_may[r];
            uint8_t nmu = dst->v_must[r] & ts.v_must[r];
            uint8_t nnt = dst->v_nont[r] | ts.v_nont[r];
            if (nma != dst->v_may[r] || nmu != dst->v_must[r] || nnt != dst->v_nont[r]) {
              dst->v_may[r] = nma; dst->v_must[r] = nmu; dst->v_nont[r] = nnt; chg = 1;
            }
            if (!dst->v_orig[r] && ts.v_orig[r]) dst->v_orig[r] = ts.v_orig[r];
            dst->v_alias[r] |= ts.v_alias[r];
          }
          for (int sp = 0; sp < g.nspill; sp++) {
            for (int l = 0; l < LANE_MAX; l++) {
              uint8_t nma = dst->vl_may[sp][l] | ts.vl_may[sp][l];
              uint8_t nmu = dst->vl_must[sp][l] & ts.vl_must[sp][l];
              uint8_t nnt = dst->vl_nont[sp][l] | ts.vl_nont[sp][l];
              if (nma != dst->vl_may[sp][l] || nmu != dst->vl_must[sp][l] || nnt != dst->vl_nont[sp][l]) {
                dst->vl_may[sp][l] = nma; dst->vl_must[sp][l] = nmu; dst->vl_nont[sp][l] = nnt; chg = 1;
              }
              if (!dst->vl_orig[sp][l] && ts.vl_orig[sp][l]) dst->vl_orig[sp][l] = ts.vl_orig[sp][l];
              dst->vl_alias[sp][l] |= ts.vl_alias[sp][l];
            }
          }
        }
      }
    }
    if (!chg) { converged_2 = 1; break; }
  }
  if (!converged_2) st->precision_losses++;

  // Final reporting pass
  int hit_w47_conf = 0, hit_w47_corr = 0, hit_w47_wf = 0, hit_w47_reuse = 0, hit_w03_conf = 0;
  for (int bi = 0; bi < g.nblocks; bi++) {
    if (!tvis[bi]) continue;
    const ScanBlock *blk = &g.blocks[bi];

    TaintState ts = tin[bi];
    int block_has_tainted_read = 0;
    for (uint32_t k = 0; k < blk->count; k++) {
      uint32_t oi = blk->first + k;
      const ScanOp *o = &g.ops[oi];
      for (uint8_t r = 0; r < o->nsread; r++)
        if (!o->sread[r].is_image_desc && o->sread[r].use_kind != USE_NONE && ts.s_may[o->sread[r].reg]) { block_has_tainted_read = 1; break; }
      if (!block_has_tainted_read) {
        for (uint8_t r = 0; r < o->nvread; r++) {
          if (o->vread[r].use_kind != USE_NONE) {
            uint8_t vr = o->vread[r].reg;
            if (ts.v_may[vr]) { block_has_tainted_read = 1; break; }
            int sp = g.spill_slot[vr];
            if (sp >= 0) {
              for (int l = 0; l < LANE_MAX; l++) if (ts.vl_may[sp][l]) { block_has_tainted_read = 1; break; }
            }
          }
        }
      }
      if (block_has_tainted_read) break;
      stepTaintOp(&g, o, oi, op_seed_mask, op_alias_mask, op_vseed_mask, &ts);
    }
    if (!block_has_tainted_read) continue;

    uint8_t (*live_s)[SR_MAX] = calloc(blk->count, SR_MAX);
    uint8_t (*live_v)[VR_MAX] = calloc(blk->count, VR_MAX);
    if (!live_s || !live_v) {
      st->oom_errors++;
      free(live_s); free(live_v);
      break;
    }
    Demand d = b_out[bi];
    for (int k = (int)blk->count - 1; k >= 0; k--) {
      memcpy(live_s[k], d.s, SR_MAX);
      memcpy(live_v[k], d.v, VR_MAX);
      for (int vr = 0; vr < VR_MAX; vr++) {
        int sp = g.spill_slot[vr];
        if (sp >= 0) {
          for (int l = 0; l < LANE_MAX; l++) live_v[k][vr] |= d.vl[sp][l];
        }
      }
      uint32_t oi = blk->first + (uint32_t)k;
      const ScanOp *o = &g.ops[oi];
      if (o->copy_kind == COPY_S_MOV32) {
        uint8_t dm = d.s[o->copy_dst]; d.s[o->copy_dst] = 0;
        if (dm && o->copy_s0 < SR_MAX) d.s[o->copy_s0] |= dm;
      } else if (o->copy_kind == COPY_S_MOV64) {
        uint8_t dm0 = d.s[o->copy_dst], dm1 = (o->copy_dst + 1 < SR_MAX) ? d.s[o->copy_dst + 1] : 0;
        d.s[o->copy_dst] = 0; if (o->copy_dst + 1 < SR_MAX) d.s[o->copy_dst + 1] = 0;
        if (dm0 && o->copy_s0 < SR_MAX) d.s[o->copy_s0] |= dm0;
        if (dm1 && o->copy_s0 + 1 < SR_MAX) d.s[o->copy_s0 + 1] |= dm1;
      } else if (o->copy_kind == COPY_S_CMOV32 || o->copy_kind == COPY_S_CMOV64) {
        int nw = (o->copy_kind == COPY_S_CMOV64) ? 2 : 1;
        for (int q = 0; q < nw; q++)
          if (o->copy_dst + q < SR_MAX && d.s[o->copy_dst + q] && o->copy_s0 + q < SR_MAX) d.s[o->copy_s0 + q] |= d.s[o->copy_dst + q];
      } else if (o->copy_kind == COPY_S_CSELECT32 || o->copy_kind == COPY_S_CSELECT64) {
        int nw = (o->copy_kind == COPY_S_CSELECT64) ? 2 : 1;
        for (int q = 0; q < nw; q++) {
          if (o->copy_dst + q >= SR_MAX) continue;
          uint8_t dm = d.s[o->copy_dst + q]; d.s[o->copy_dst + q] = 0;
          if (dm) { if (o->copy_s0 + q < SR_MAX) d.s[o->copy_s0 + q] |= dm; if (o->copy_s1 + q < SR_MAX) d.s[o->copy_s1 + q] |= dm; }
        }
      } else if (o->copy_kind == COPY_V_MOV32) {
        uint8_t dm = d.v[o->copy_dst]; int sp = g.spill_slot[o->copy_dst];
        if (sp >= 0) { for (int l = 0; l < LANE_MAX; l++) { dm |= d.vl[sp][l]; d.vl[sp][l] = 0; } }
        d.v[o->copy_dst] = 0;
        if (dm) { if (o->copy_s0 < SR_MAX) d.s[o->copy_s0] |= dm; else if (o->copy_s0 >= 256 && o->copy_s0 < 512) d.v[o->copy_s0 - 256] |= dm; }
      } else if (o->copy_kind == COPY_V_RFL32) {
        uint8_t dm = d.s[o->copy_dst]; d.s[o->copy_dst] = 0;
        if (dm) { if (o->copy_s0 < SR_MAX) d.s[o->copy_s0] |= dm; else if (o->copy_s0 >= 256 && o->copy_s0 < 512) d.v[o->copy_s0 - 256] |= dm; }
      } else if (o->copy_kind == COPY_V_WRITELANE) {
        uint8_t dm = d.v[o->copy_dst]; int sp = g.spill_slot[o->copy_dst];
        if (sp >= 0) { if (o->copy_lane >= 0) { dm |= d.vl[sp][o->copy_lane]; d.vl[sp][o->copy_lane] = 0; } else { for (int l = 0; l < LANE_MAX; l++) dm |= d.vl[sp][l]; } }
        if (dm) { if (o->copy_s0 < SR_MAX) d.s[o->copy_s0] |= dm; else if (o->copy_s0 >= 256 && o->copy_s0 < 512) d.v[o->copy_s0 - 256] |= dm; }
      } else if (o->copy_kind == COPY_V_READLANE) {
        uint8_t dm = d.s[o->copy_dst]; d.s[o->copy_dst] = 0;
        if (dm) {
          if (o->copy_s0 < SR_MAX) d.s[o->copy_s0] |= dm;
          else if (o->copy_s0 >= 256 && o->copy_s0 < 512) {
            uint8_t vr = (uint8_t)(o->copy_s0 - 256); int sp = g.spill_slot[vr];
            if (o->copy_lane >= 0 && sp >= 0) d.vl[sp][o->copy_lane] |= dm; else d.v[vr] |= dm;
          }
        }
      } else {
        for (uint8_t j = 0; j < o->nsdef; j++) d.s[o->sdef[j]] = 0;
        for (uint8_t j = 0; j < o->nvdef; j++) {
          uint8_t vr = o->vdef[j]; d.v[vr] = 0;
          int sp = g.spill_slot[vr]; if (sp >= 0) memset(d.vl[sp], 0, LANE_MAX);
        }
      }
      if (o->is_img_op) {
        unsigned tw = o->img_r128 ? 4u : 8u;
        for (unsigned w = 0; w < tw; w++)
          if (o->img_rs + w < SR_MAX) d.s[o->img_rs + w] |= (uint8_t)(1u << w);
      }
    }

    ts = tin[bi];
    for (uint32_t k = 0; k < blk->count; k++) {
      uint32_t oi = blk->first + k;
      const ScanOp *o = &g.ops[oi];

      uint8_t may_mask = 0, must_mask = 0, live_mask = 0;
      uint8_t s_read_mask = 0, v_read_mask = 0;
      int hit_kind = USE_NONE;
      uint32_t hit_orig = 0;
      int hit_alias = 0;
      int has_w47_unoverwritten = 0;

      for (uint8_t r = 0; r < o->nsread; r++) {
        const SRead *sr = &o->sread[r];
        if (sr->is_image_desc || sr->use_kind == USE_NONE) continue;
        uint8_t ma = ts.s_may[sr->reg];
        if (ma) {
          may_mask |= ma;
          must_mask |= ts.s_must[sr->reg];
          live_mask |= (uint8_t)(ma & live_s[k][sr->reg]);
          s_read_mask |= ma;
          if ((ma & 0xF0u) && !ts.s_nont[sr->reg]) has_w47_unoverwritten = 1;
          if (hit_kind == USE_NONE) hit_kind = sr->use_kind;
          if (!hit_orig) hit_orig = ts.s_orig[sr->reg];
          hit_alias |= ts.s_alias[sr->reg];
        }
      }
      for (uint8_t r = 0; r < o->nvread; r++) {
        const VRead *vr = &o->vread[r];
        if (vr->use_kind == USE_NONE) continue;
        uint8_t ma = ts.v_may[vr->reg], mu = ts.v_must[vr->reg];
        if ((ts.v_may[vr->reg] & 0xF0u) && !ts.v_nont[vr->reg]) has_w47_unoverwritten = 1;
        uint32_t orig = ts.v_orig[vr->reg];
        uint8_t al = ts.v_alias[vr->reg];
        int sp = g.spill_slot[vr->reg];
        if (sp >= 0) {
          for (int l = 0; l < LANE_MAX; l++) {
            if (ts.vl_may[sp][l]) {
              ma |= ts.vl_may[sp][l];
              mu |= ts.vl_must[sp][l];
              if ((ts.vl_may[sp][l] & 0xF0u) && !ts.vl_nont[sp][l]) has_w47_unoverwritten = 1;
              if (!orig) orig = ts.vl_orig[sp][l];
              al |= ts.vl_alias[sp][l];
            }
          }
        }
        if (ma) {
          may_mask |= ma;
          must_mask |= mu;
          live_mask |= (uint8_t)(ma & live_v[k][vr->reg]);
          v_read_mask |= ma;
          if (hit_kind == USE_NONE) hit_kind = vr->use_kind;
          if (!hit_orig) hit_orig = orig;
          hit_alias |= al;
        }
      }

      int is_waterfall = (o->is_veq_cmp && s_read_mask != 0 && s_read_mask == v_read_mask);

      if (may_mask & 0xF0u) {
        int confirmed = ((must_mask & 0xF0u) != 0) || ((live_mask & 0xF0u) != 0);
        if (is_waterfall && confirmed) {
          hit_w47_wf = 1;
          st->w47_waterfall_sites++;
        } else {
          Finding f;
          memset(&f, 0, sizeof f);
          snprintf(f.shader_key, sizeof f.shader_key, "%s", key);
          snprintf(f.source_set, sizeof f.source_set, "%s", source_set);
          f.stage = p->stage;
          f.use_pc = o->pc_words * 4u;
          snprintf(f.use_op, sizeof f.use_op, "%s", o->inst.row->name);
          f.use_kind = hit_kind;
          f.via_alias_load = (uint8_t)hit_alias;
          f.is_must = (uint8_t)((must_mask & 0xF0u) != 0);
          f.is_live_mimg = (uint8_t)((live_mask & 0xF0u) != 0);
          f.nont_overwrite = (uint8_t)(!has_w47_unoverwritten);
          if (hit_orig == 0xffffffffu) {
            f.origin_pc = 0xffffffffu;
            snprintf(f.origin_op, sizeof f.origin_op, "entry_sgpr");
          } else if (hit_orig > 0 && hit_orig <= g.nops) {
            f.origin_pc = g.ops[hit_orig - 1u].pc_words * 4u;
            snprintf(f.origin_op, sizeof f.origin_op, "%s", g.ops[hit_orig - 1u].inst.row->name);
          } else {
            f.origin_pc = 0xffffffffu;
            snprintf(f.origin_op, sizeof f.origin_op, "unknown");
          }
          if (confirmed) {
            f.dword_mask = (must_mask & 0xF0u) ? (uint8_t)(must_mask & 0xF0u) : (uint8_t)(live_mask & 0xF0u);
            f.finding_class = CLASS_CONFIRMED;
            hit_w47_conf = 1;
            st->w47_confirmed_sites++;
            addFindingTo(&st->items, &st->count, &st->cap, &f, st);
          } else if (has_w47_unoverwritten) {
            // Nothing else overwrote this register on any path: an unresolved correlated-branch read.
            f.dword_mask = (uint8_t)(may_mask & 0xF0u);
            f.finding_class = CLASS_UNRESOLVED_CORRELATED;
            hit_w47_corr = 1;
            st->w47_unresolved_corr_sites++;
            addFindingTo(&st->items, &st->count, &st->cap, &f, st);
          } else {
            f.dword_mask = (uint8_t)(may_mask & 0xF0u);
            f.finding_class = CLASS_MAY_OVERWRITTEN_REUSE;
            hit_w47_reuse = 1;
            st->w47_may_reuse_sites++;
            if (g_capture_may_reuse)
              addFindingTo(&st->may_reuse_items, &st->may_reuse_count, &st->may_reuse_cap, &f, st);
          }
        }
      } else if ((must_mask & 0x0Fu) || (live_mask & 0x0Fu)) {
        if (!is_waterfall) {
          hit_w03_conf = 1;
          st->w03_confirmed_sites++;
        }
      }

      stepTaintOp(&g, o, oi, op_seed_mask, op_alias_mask, op_vseed_mask, &ts);
    }

    free(live_s);
    free(live_v);
  }

  if (hit_w47_conf) st->shaders_w47_confirmed++;
  if (hit_w47_corr) st->shaders_w47_unresolved_corr++;
  if (hit_w47_wf) st->shaders_w47_waterfall++;
  if (hit_w47_reuse) st->shaders_w47_may_reuse++;
  if (hit_w03_conf) st->shaders_w03_confirmed++;

  free(b_out);
  free(tin); free(tvis);
  free(op_seed_mask); free(op_vseed_mask); free(op_alias_mask);
  freeCfg(&g);
}

// Blob deduplication by SHA-256
typedef struct {
  uint8_t (*keys)[32];
  size_t count, cap;
  uint32_t *ht;
  size_t ht_cap;
} HashSet;

static void hsFree(HashSet *hs) { free(hs->keys); free(hs->ht); memset(hs, 0, sizeof *hs); }

static int hsInsert(HashSet *hs, const uint8_t dig[32], ScanStats *st) {
  if ((hs->count + 1) * 2 > hs->ht_cap) {
    size_t nc = hs->ht_cap ? hs->ht_cap * 2 : 4096;
    uint32_t *nht = calloc(nc, sizeof(uint32_t));
    if (!nht) { st->oom_errors++; return -1; }
    for (size_t i = 0; i < hs->count; i++) {
      uint64_t h; memcpy(&h, hs->keys[i], 8);
      size_t slot = (size_t)(h & (nc - 1));
      while (nht[slot]) slot = (slot + 1) & (nc - 1);
      nht[slot] = (uint32_t)(i + 1);
    }
    free(hs->ht); hs->ht = nht; hs->ht_cap = nc;
  }
  uint64_t h; memcpy(&h, dig, 8);
  size_t slot = (size_t)(h & (hs->ht_cap - 1));
  while (hs->ht[slot]) {
    uint32_t idx = hs->ht[slot] - 1;
    if (memcmp(hs->keys[idx], dig, 32) == 0) return 0;
    slot = (slot + 1) & (hs->ht_cap - 1);
  }
  if (hs->count == hs->cap) {
    size_t nc = hs->cap ? hs->cap * 2 : 2048;
    uint8_t (*nk)[32] = realloc(hs->keys, nc * 32);
    if (!nk) { st->oom_errors++; return -1; }
    hs->keys = nk;
    hs->cap = nc;
  }
  memcpy(hs->keys[hs->count], dig, 32);
  hs->ht[slot] = (uint32_t)(hs->count + 1);
  hs->count++;
  return 1;
}

static void sha256Hex(const void *buf, size_t len, uint8_t dig[32], char hex[65]) {
  CC_SHA256(buf, (CC_LONG)len, dig);
  static const char H[] = "0123456789abcdef";
  for (int i = 0; i < 32; i++) { hex[2 * i] = H[dig[i] >> 4]; hex[2 * i + 1] = H[dig[i] & 15]; }
  hex[64] = '\0';
}

static void scanBlob(const void *buf, size_t len, const char *label_key, const char *source_set,
                     HashSet *seen, ScanStats *st) {
  st->total_files++;
  uint8_t dig[32];
  char hex[65];
  sha256Hex(buf, len, dig, hex);
  if (seen) {
    int ins = hsInsert(seen, dig, st);
    if (ins <= 0) return;
  }
  st->unique_blobs++;

  gpuProgram prog;
  char why[160] = {0};
  if (gpuOpen(buf, len, &prog, why) != GPU_OK) {
    st->open_err++;
    recordRejectMagic(st, (const uint8_t *)buf, len, why);
    return;
  }
  st->open_ok++;
  scanProgram(&prog, (label_key && *label_key) ? label_key : hex, source_set, st);
  gpuClose(&prog);
}

static void scanDir(const char *path, const char *source_set, HashSet *seen, ScanStats *st) {
  DIR *d = opendir(path);
  if (!d) {
    fprintf(stderr, "scan_descwords: error: cannot open dir %s: %s\n", path, strerror(errno));
    st->io_errors++;
    return;
  }
  struct dirent *e;
  while ((e = readdir(d)) != NULL) {
    if (e->d_name[0] == '.' && (e->d_name[1] == '\0' || (e->d_name[1] == '.' && e->d_name[2] == '\0'))) continue;
    char full[1024];
    int wn = snprintf(full, sizeof full, "%s/%s", path, e->d_name);
    if (wn < 0 || (size_t)wn >= sizeof full) {
      fprintf(stderr, "scan_descwords: error: path too long under %s/%s\n", path, e->d_name);
      st->io_errors++;
      continue;
    }
    struct stat sb;
    if (lstat(full, &sb) != 0) {
      fprintf(stderr, "scan_descwords: error: lstat failed on %s: %s\n", full, strerror(errno));
      st->io_errors++;
      continue;
    }
    if (S_ISDIR(sb.st_mode)) {
      scanDir(full, source_set, seen, st);
    } else if (S_ISREG(sb.st_mode)) {
      size_t nlen = strlen(e->d_name);
      int is_dxbc = (nlen > 5 && strcmp(e->d_name + nlen - 5, ".dxbc") == 0);
      int is_bin = (nlen > 4 && strcmp(e->d_name + nlen - 4, ".bin") == 0);
      if (!is_dxbc && !is_bin) continue;
      if (sb.st_size == 0) {
        st->total_files++;
        st->unique_blobs++;
        st->open_err++;
        recordRejectMagic(st, (const uint8_t *)"", 0, "empty");
        continue;
      }
      FILE *fp = fopen(full, "rb");
      if (!fp) {
        fprintf(stderr, "scan_descwords: error: cannot open %s: %s\n", full, strerror(errno));
        st->io_errors++;
        continue;
      }
      if (sb.st_size > (off_t)SCAN_MAX_FILE) {
        uint8_t hdr[28] = {0};
        size_t got = fread(hdr, 1, sizeof hdr, fp);
        fclose(fp);
        int is_single_dxbc = (got >= 4 && memcmp(hdr, "DXBC", 4) == 0);
        if (is_single_dxbc && is_bin && got == sizeof hdr) {
          uint32_t dxbc_len = 0;
          memcpy(&dxbc_len, hdr + 24, 4);
          // Multi-record capture archive (e.g. mcap blobs.bin) whose first record happens to be a small DXBC blob.
          if (dxbc_len >= 32 && (off_t)dxbc_len < sb.st_size) is_single_dxbc = 0;
        }
        if (is_single_dxbc) {
          fprintf(stderr, "scan_descwords: error: DXBC file exceeds %uB cap: %s (%lldB)\n",
                  SCAN_MAX_FILE, full, (long long)sb.st_size);
          st->io_errors++;
        } else {
          // Oversized non-DXBC binary or multi-record capture archive: record magic without loading into RAM.
          st->total_files++;
          st->unique_blobs++;
          st->open_err++;
          if (got >= 4 && memcmp(hdr, "DXBC", 4) == 0)
            recordRejectMagic(st, (const uint8_t *)"ARCH", 4, "oversized_archive_dxbc0");
          else
            recordRejectMagic(st, hdr, got, "oversized_non_dxbc");
        }
        continue;
      }
      uint8_t *buf = malloc((size_t)sb.st_size);
      if (!buf) {
        st->oom_errors++;
        fclose(fp);
        continue;
      }
      if (fread(buf, 1, (size_t)sb.st_size, fp) != (size_t)sb.st_size) {
        fprintf(stderr, "scan_descwords: error: short read on %s\n", full);
        st->io_errors++;
        free(buf);
        fclose(fp);
        continue;
      }
      fclose(fp);
      char stem[65] = {0};
      size_t slen = is_dxbc ? (nlen - 5) : (nlen - 4);
      if (slen > 64) slen = 64;
      memcpy(stem, e->d_name, slen);
      stem[slen] = '\0';
      scanBlob(buf, (size_t)sb.st_size, stem, source_set, seen, st);
      free(buf);
    } else {
      st->skipped_nonregular++;
    }
  }
  closedir(d);
}

static void scanXnw(const char *path, const char *source_set, HashSet *seen, ScanStats *st) {
  FILE *fp = fopen(path, "rb");
  if (!fp) {
    fprintf(stderr, "scan_descwords: error: cannot open xnw %s: %s\n", path, strerror(errno));
    st->io_errors++;
    return;
  }
  for (;;) {
    XnwItemHdr h;
    size_t got = fread(&h, 1, sizeof h, fp);
    if (got == 0) {
      if (ferror(fp)) {
        fprintf(stderr, "scan_descwords: error: read error on xnw %s\n", path);
        st->io_errors++;
      }
      break;
    }
    if (got != sizeof h) {
      fprintf(stderr, "scan_descwords: error: truncated xnw header (%zu/%zu bytes) in %s\n", got, sizeof h, path);
      st->io_errors++;
      break;
    }
    if (h.magic != XNW_MAGIC) {
      fprintf(stderr, "scan_descwords: error: bad xnw magic 0x%08x in %s\n", h.magic, path);
      st->io_errors++;
      break;
    }
    if (h.blob_len[0] > XNW_MAX_BLOB || h.blob_len[1] > XNW_MAX_BLOB || h.blob_len[2] > XNW_MAX_BLOB) {
      fprintf(stderr, "scan_descwords: error: oversized blob in xnw %s (%u,%u,%u)\n",
              path, h.blob_len[0], h.blob_len[1], h.blob_len[2]);
      st->io_errors++;
      break;
    }
    for (int i = 0; i < 3; i++) {
      if (!h.blob_len[i]) continue;
      uint8_t *buf = malloc(h.blob_len[i]);
      if (!buf) {
        st->oom_errors++;
        fclose(fp);
        return;
      }
      if (fread(buf, 1, h.blob_len[i], fp) != h.blob_len[i]) {
        fprintf(stderr, "scan_descwords: error: truncated xnw blob (stage %d, %uB) in %s\n", i, h.blob_len[i], path);
        st->io_errors++;
        free(buf);
        fclose(fp);
        return;
      }
      scanBlob(buf, h.blob_len[i], NULL, source_set, seen, st);
      free(buf);
    }
  }
  fclose(fp);
}

// Synthetic RDNA2 unit tests & negative control
static uint64_t encSmemLoad(unsigned op, unsigned base_pair, unsigned dst, unsigned soff, int32_t off) {
  uint32_t w0 = (0x3du << 26) | ((op & 0xffu) << 18) | ((dst & 0x7fu) << 6) | ((base_pair / 2u) & 0x3fu);
  uint32_t w1 = ((soff & 0x7fu) << 25) | ((uint32_t)off & 0x1fffffu);
  return (uint64_t)w0 | ((uint64_t)w1 << 32);
}

static uint64_t encImageLoad(unsigned rs, unsigned vaddr, unsigned vdata, unsigned dmask) {
  uint32_t w0 = (0x3cu << 26) | (1u << 12) | ((dmask & 0xfu) << 8) | (1u << 3);
  uint32_t w1 = (((rs / 4u) & 0x1fu) << 16) | ((vdata & 0xffu) << 8) | (vaddr & 0xffu);
  return (uint64_t)w0 | ((uint64_t)w1 << 32);
}

static uint32_t encSop1(unsigned op, unsigned dst, unsigned s0) {
  return (0x17du << 23) | ((dst & 0x7fu) << 16) | ((op & 0xffu) << 8) | (s0 & 0xffu);
}

static uint32_t encSop2(unsigned op, unsigned dst, unsigned s0, unsigned s1) {
  return (2u << 30) | ((op & 0x7fu) << 23) | ((dst & 0x7fu) << 16) | ((s1 & 0xffu) << 8) | (s0 & 0xffu);
}

static uint32_t encSopp(unsigned op, int16_t simm16) {
  return (0x17fu << 23) | ((op & 0x7fu) << 16) | ((uint16_t)simm16);
}

static uint32_t encVop1(unsigned op, unsigned vdst, unsigned src0) {
  return (0x3fu << 25) | ((vdst & 0xffu) << 17) | ((op & 0xffu) << 9) | (src0 & 0x1ffu);
}

static uint32_t encVop2(unsigned op, unsigned vdst, unsigned src0, unsigned vsrc1) {
  return ((op & 0x3fu) << 25) | ((vdst & 0xffu) << 17) | ((vsrc1 & 0xffu) << 9) | (src0 & 0x1ffu);
}

static uint64_t encVop3(unsigned op, unsigned dst, unsigned s0, unsigned s1, unsigned s2) {
  uint32_t w0 = (0x35u << 26) | ((op & 0x3ffu) << 16) | (dst & 0xffu);
  uint32_t w1 = ((s2 & 0x1ffu) << 18) | ((s1 & 0x1ffu) << 9) | (s0 & 0x1ffu);
  return (uint64_t)w0 | ((uint64_t)w1 << 32);
}

static uint64_t encGlobalStore(unsigned op, unsigned vaddr, unsigned vdata, unsigned saddr) {
  uint32_t w0 = (0x37u << 26) | ((op & 0x7fu) << 18) | (2u << 14);
  uint32_t w1 = ((saddr & 0x7fu) << 16) | ((vdata & 0xffu) << 8) | (vaddr & 0xffu);
  return (uint64_t)w0 | ((uint64_t)w1 << 32);
}

static void push1(uint32_t *buf, uint32_t *n, uint32_t w) { buf[(*n)++] = w; }
static void push2(uint32_t *buf, uint32_t *n, uint64_t q) {
  buf[(*n)++] = (uint32_t)q;
  buf[(*n)++] = (uint32_t)(q >> 32);
}

// Returns 0 on PASS, 1 only when neg_mode==1 and injected fault was caught,
// and 2 on ANY internal self-test / harness failure.
static int runSelfTest(int neg_mode) {
  uint32_t code[64];
  uint32_t n = 0;

  // Test 1: Clean shader + post-clobber ALU (must not false-positive)
  n = 0;
  push2(code, &n, encSmemLoad(3, 2, 8, SR_NULL, 0x20));
  push2(code, &n, encImageLoad(8, 0, 4, 0xf));
  push1(code, &n, encSop1(3, 12, 128));
  push1(code, &n, encSop2(14, 16, 12, 129));
  push1(code, &n, encSopp(1, 0));
  {
    gpuProgram p = {.code = code, .words = n, .stage = GPU_COMPUTE};
    ScanStats st = {0};
    scanProgram(&p, "selftest_clean", "selftest", &st);
    if (st.decode_err_shaders != 0 || st.w47_confirmed_sites != 0 ||
        st.w47_unresolved_corr_sites != 0 || st.shaders_with_mimg != 1) {
      fprintf(stderr, "FAIL selftest_clean\n"); free(st.items); free(st.may_reuse_items); return 2;
    }
    free(st.items); free(st.may_reuse_items);
  }

  // Test 2: Direct ALU read of w4 (GetDimensions pattern)
  n = 0;
  push2(code, &n, encSmemLoad(3, 2, 8, SR_NULL, 0x20));
  push1(code, &n, encSop2(14, 16, 12, 129));
  push2(code, &n, encImageLoad(8, 0, 4, 0xf));
  push1(code, &n, encSopp(1, 0));
  {
    gpuProgram p = {.code = code, .words = n, .stage = GPU_PIXEL};
    ScanStats st = {0};
    scanProgram(&p, "selftest_direct_alu_w4", "selftest", &st);
    if (st.decode_err_shaders != 0 || st.w47_confirmed_sites != 1 || st.count != 1 ||
        st.items[0].dword_mask != (1u << 4) || st.items[0].use_kind != USE_ALU_SCALAR) {
      fprintf(stderr, "FAIL selftest_direct_alu_w4\n"); free(st.items); free(st.may_reuse_items); return 2;
    }
    free(st.items); free(st.may_reuse_items);
  }

  // Test 3: Copy propagation + vector ALU read of w5
  n = 0;
  push2(code, &n, encSmemLoad(3, 2, 8, SR_NULL, 0x40));
  push1(code, &n, encSop1(3, 20, 13));
  push1(code, &n, encVop2(37, 10, 20, 1));
  push2(code, &n, encImageLoad(8, 0, 4, 0xf));
  push1(code, &n, encSopp(1, 0));
  {
    gpuProgram p = {.code = code, .words = n, .stage = GPU_COMPUTE};
    ScanStats st = {0};
    scanProgram(&p, "selftest_copy_valu_w5", "selftest", &st);
    if (st.decode_err_shaders != 0 || st.w47_confirmed_sites != 1 || st.count != 1 ||
        st.items[0].dword_mask != (1u << 5) || st.items[0].use_kind != USE_ALU_VECTOR) {
      fprintf(stderr, "FAIL selftest_copy_valu_w5\n"); free(st.items); free(st.may_reuse_items); return 2;
    }
    free(st.items); free(st.may_reuse_items);
  }

  // Test 4: Store of w6 via v_mov_b32 -> global_store_dword
  n = 0;
  push2(code, &n, encSmemLoad(3, 2, 8, SR_NULL, 0x0));
  push2(code, &n, encImageLoad(8, 0, 4, 0xf));
  push1(code, &n, encVop1(1, 2, 14));
  push2(code, &n, encGlobalStore(28, 0, 2, 4));
  push1(code, &n, encSopp(1, 0));
  {
    gpuProgram p = {.code = code, .words = n, .stage = GPU_COMPUTE};
    ScanStats st = {0};
    scanProgram(&p, "selftest_store_w6", "selftest", &st);
    if (st.decode_err_shaders != 0 || st.w47_confirmed_sites != 1 || st.count != 1 ||
        st.items[0].dword_mask != (1u << 6) || st.items[0].use_kind != USE_STORE) {
      fprintf(stderr, "FAIL selftest_store_w6\n"); free(st.items); free(st.may_reuse_items); return 2;
    }
    free(st.items); free(st.may_reuse_items);
  }

  // Test 5: Clean SGPR lane spill/reload (v_writelane -> v_readlane)
  n = 0;
  push2(code, &n, encSmemLoad(3, 2, 8, SR_NULL, 0x0));
  push2(code, &n, encVop3(865, 30, 12, 128 + 3, 0));
  push2(code, &n, encVop3(865, 30, 0, 128 + 5, 0));
  push2(code, &n, encVop3(864, 22, 256 + 30, 128 + 5, 0));
  push1(code, &n, encSop2(14, 23, 22, 129));
  push2(code, &n, encVop3(864, 12, 256 + 30, 128 + 3, 0));
  push2(code, &n, encImageLoad(8, 0, 4, 0xf));
  push1(code, &n, encSopp(1, 0));
  {
    gpuProgram p = {.code = code, .words = n, .stage = GPU_COMPUTE};
    ScanStats st = {0};
    scanProgram(&p, "selftest_spill_clean", "selftest", &st);
    if (st.decode_err_shaders != 0 || st.w47_confirmed_sites != 0 || st.w47_unresolved_corr_sites != 0) {
      fprintf(stderr, "FAIL selftest_spill_clean\n"); free(st.items); free(st.may_reuse_items); return 2;
    }
    free(st.items); free(st.may_reuse_items);
  }

  // Test 6: Dead-T# overwritten on alternate predecessor by non-T# s_buffer_load_dwordx8 -> may_overwritten_reuse
  n = 0;
  push2(code, &n, encSmemLoad(3, 2, 8, SR_NULL, 0x0));  // B0: load T# into s[8:15]
  push2(code, &n, encImageLoad(8, 0, 4, 0xf));          // B0: consume T# (dead afterwards)
  push1(code, &n, encSopp(5, 2));                       // B0: s_cbranch_scc1 +2 -> skips B1
  push2(code, &n, encSmemLoad(11, 4, 8, SR_NULL, 0x0)); // B1: s_buffer_load_dwordx8 s[8:15], s[4:7], 0 (non-T#!)
  push1(code, &n, encSop2(14, 20, 12, 129));            // B2: s_and_b32 s20, s12, 1 (may_overwritten_reuse)
  push1(code, &n, encSopp(1, 0));
  {
    gpuProgram p = {.code = code, .words = n, .stage = GPU_PIXEL};
    ScanStats st = {0};
    scanProgram(&p, "selftest_may_overwritten_reuse", "selftest", &st);
    if (st.decode_err_shaders != 0 || st.w47_confirmed_sites != 0 ||
        st.w47_unresolved_corr_sites != 0 || st.w47_may_reuse_sites != 1) {
      fprintf(stderr, "FAIL selftest_may_overwritten_reuse: decode=%llu conf=%llu corr=%llu reuse=%llu\n",
              (unsigned long long)st.decode_err_shaders, (unsigned long long)st.w47_confirmed_sites,
              (unsigned long long)st.w47_unresolved_corr_sites, (unsigned long long)st.w47_may_reuse_sites);
      free(st.items); free(st.may_reuse_items); return 2;
    }
    free(st.items); free(st.may_reuse_items);
  }

  // Test 7: Benign waterfall equality compare (v_cmp_eq_u64 comparing T# vs readfirstlane(T#))
  n = 0;
  push2(code, &n, encSmemLoad(3, 2, 8, SR_NULL, 0x0));
  push1(code, &n, encVop1(1, 20, 12));
  push1(code, &n, encVop1(1, 21, 13));
  push1(code, &n, encVop1(2, 16, 256 + 20));
  push1(code, &n, encVop1(2, 17, 256 + 21));
  push2(code, &n, encVop3(226, 0, 16, 256 + 20, 0));
  push2(code, &n, encImageLoad(8, 0, 4, 0xf));
  push1(code, &n, encSopp(1, 0));
  {
    gpuProgram p = {.code = code, .words = n, .stage = GPU_COMPUTE};
    ScanStats st = {0};
    scanProgram(&p, "selftest_waterfall", "selftest", &st);
    if (st.decode_err_shaders != 0 || st.w47_confirmed_sites != 0 ||
        st.w47_unresolved_corr_sites != 0 || st.w47_waterfall_sites != 1) {
      fprintf(stderr, "FAIL selftest_waterfall\n"); free(st.items); free(st.may_reuse_items); return 2;
    }
    free(st.items); free(st.may_reuse_items);
  }

  // A correlated-branch T# read without an overwrite must be caught as unresolved_correlated.
  n = 0;
  push1(code, &n, encSopp(5, 4));                       // B0: s_cbranch_scc1 +4 words -> skips B1
  push2(code, &n, encSmemLoad(3, 2, 8, SR_NULL, 0x0));  // B1: load T# into s[8:15]
  push2(code, &n, encImageLoad(8, 0, 4, 0xf));          // B1: consume T#
  push1(code, &n, encSop2(14, 20, 12, 129));            // B2: s_and_b32 s20, s12, 1 (unresolved_correlated)
  push1(code, &n, encSopp(1, 0));
  {
    gpuProgram p = {.code = code, .words = n, .stage = GPU_COMPUTE};
    ScanStats st = {0};
    scanProgram(&p, "selftest_unresolved_correlated", "selftest", &st);
    if (st.decode_err_shaders != 0 || st.w47_confirmed_sites != 0 ||
        st.w47_unresolved_corr_sites != 1 || st.w47_may_reuse_sites != 0 ||
        st.count != 1 || st.items[0].finding_class != CLASS_UNRESOLVED_CORRELATED) {
      fprintf(stderr, "FAIL selftest_unresolved_correlated: decode=%llu conf=%llu corr=%llu reuse=%llu\n",
              (unsigned long long)st.decode_err_shaders, (unsigned long long)st.w47_confirmed_sites,
              (unsigned long long)st.w47_unresolved_corr_sites, (unsigned long long)st.w47_may_reuse_sites);
      free(st.items); free(st.may_reuse_items); return 2;
    }
    free(st.items); free(st.may_reuse_items);
  }

  // Test 9: VOP3 ALU read of w4 (v_bfe_u32 v5, s12, 0, 16)
  n = 0;
  push2(code, &n, encSmemLoad(3, 2, 8, SR_NULL, 0x0));
  push2(code, &n, encVop3(328, 5, 12, 128, 128 + 16));  // v_bfe_u32 v5, s12 (w4!), 0, 16
  push2(code, &n, encImageLoad(8, 0, 4, 0xf));
  push1(code, &n, encSopp(1, 0));
  {
    gpuProgram p = {.code = code, .words = n, .stage = GPU_COMPUTE};
    ScanStats st = {0};
    scanProgram(&p, "selftest_vop3_bfe_w4", "selftest", &st);
    if (st.decode_err_shaders != 0 || st.w47_confirmed_sites != 1 || st.count != 1 ||
        st.items[0].dword_mask != (1u << 4) || st.items[0].use_kind != USE_ALU_VECTOR) {
      fprintf(stderr, "FAIL selftest_vop3_bfe_w4\n"); free(st.items); free(st.may_reuse_items); return 2;
    }
    free(st.items); free(st.may_reuse_items);
  }

  // Test 10: Separate-load alias detection (w7 via separate s_load_dword at off + 28) + --neg control
  n = 0;
  push2(code, &n, encSmemLoad(3, 2, 8, SR_NULL, 0x20));
  push2(code, &n, encImageLoad(8, 0, 4, 0xf));
  push2(code, &n, encSmemLoad(0, 2, 24, SR_NULL, 0x3c));
  push1(code, &n, encSop2(14, 25, 24, 129));
  push1(code, &n, encSopp(1, 0));
  {
    gpuProgram p = {.code = code, .words = n, .stage = GPU_COMPUTE};
    ScanStats st = {0};
    scanProgram(&p, "selftest_alias_w7", "selftest", &st);
    if (st.decode_err_shaders != 0 || st.w47_confirmed_sites != 1 || st.count != 1 ||
        st.items[0].dword_mask != (1u << 7) || st.items[0].via_alias_load != 1) {
      fprintf(stderr, "FAIL selftest_alias_w7 (neg_mode=%d)\n", neg_mode);
      free(st.items); free(st.may_reuse_items); return 2;
    }
    if (neg_mode) {
      fprintf(stderr, "NEG_CONTROL_CAUGHT: shader=%s class=%s mask=0x%x op=%s use=%s alias=%u must=%u\n",
              st.items[0].shader_key, findingClassName(st.items[0].finding_class),
              st.items[0].dword_mask, st.items[0].use_op,
              useKindName(st.items[0].use_kind), st.items[0].via_alias_load, st.items[0].is_must);
      free(st.items); free(st.may_reuse_items);
      return 1; // Exit 1 only when --neg caught the planted fault.
    }
    free(st.items); free(st.may_reuse_items);
  }

  if (neg_mode) {
    fprintf(stderr, "FAIL neg_control_missed\n");
    return 2;
  }
  printf("scan_descwords self-test: PASS (10/10 synthetic RDNA2 cases)\n");
  return 0;
}

static void formatDwordMask(uint8_t m, char out[32]) {
  size_t pos = 0;
  for (int w = 0; w < 8; w++) {
    if ((m >> w) & 1u) {
      if (pos) out[pos++] = ',';
      out[pos++] = 'w';
      out[pos++] = (char)('0' + w);
    }
  }
  out[pos] = '\0';
}

static int writeFindingsTsv(const char *path, const Finding *items, size_t count, int to_stdout_if_null) {
  FILE *out = NULL;
  if (path) {
    out = fopen(path, "w");
    if (!out) {
      fprintf(stderr, "scan_descwords: error: cannot write %s: %s\n", path, strerror(errno));
      return 0;
    }
  } else if (to_stdout_if_null && count > 0) {
    out = stdout;
  } else {
    return 1;
  }
  fprintf(out, "shader_key\tsource_set\tstage\tclass\tdwords\tuse_pc\tuse_op\tuse_kind\torigin_pc\torigin_op\talias\tmust\tlive_mimg\tnont_overwrite\n");
  for (size_t i = 0; i < count; i++) {
    const Finding *f = &items[i];
    char dw[32];
    formatDwordMask(f->dword_mask, dw);
    fprintf(out, "%s\t%s\t%s\t%s\t%s\t0x%04x\t%s\t%s\t",
            f->shader_key, f->source_set, stageName(f->stage), findingClassName(f->finding_class),
            dw, f->use_pc, f->use_op, useKindName(f->use_kind));
    if (f->origin_pc == 0xffffffffu) fprintf(out, "entry");
    else fprintf(out, "0x%04x", f->origin_pc);
    fprintf(out, "\t%s\t%u\t%u\t%u\t%u\n",
            f->origin_op, f->via_alias_load, f->is_must, f->is_live_mimg, f->nont_overwrite);
  }
  if (path) {
    if (fclose(out) != 0) {
      fprintf(stderr, "scan_descwords: error: fclose failed on %s: %s\n", path, strerror(errno));
      return 0;
    }
  }
  return 1;
}

int main(int argc, char **argv) {
  silenceIsaTables();
  int do_selftest = 0, neg_mode = 0, check_clean = 0, strict_may = 0;
  const char *tsv_path = NULL, *may_reuse_tsv_path = NULL;
  const char *dirs[16]; int ndirs = 0;
  const char *xnws[16]; int nxnws = 0;

  for (int i = 1; i < argc; i++) {
    if (!strcmp(argv[i], "--self-test")) do_selftest = 1;
    else if (!strcmp(argv[i], "--neg")) { do_selftest = 1; neg_mode = 1; }
    else if (!strcmp(argv[i], "--check-clean")) check_clean = 1;
    else if (!strcmp(argv[i], "--strict-may")) { check_clean = 1; strict_may = 1; }
    else if (!strcmp(argv[i], "--dir") && i + 1 < argc && ndirs < 16) dirs[ndirs++] = argv[++i];
    else if (!strcmp(argv[i], "--xnw") && i + 1 < argc && nxnws < 16) xnws[nxnws++] = argv[++i];
    else if (!strcmp(argv[i], "--tsv") && i + 1 < argc) tsv_path = argv[++i];
    else if (!strcmp(argv[i], "--tsv-may-reuse") && i + 1 < argc) { may_reuse_tsv_path = argv[++i]; g_capture_may_reuse = 1; }
    else if (!strcmp(argv[i], "--disasm") && i + 1 < argc) g_disasm_key = argv[++i];
    else {
      fprintf(stderr, "usage: %s [--self-test] [--neg] [--check-clean] [--strict-may] [--disasm <prefix>] [--dir <path>]... [--xnw <path>]... [--tsv <out.tsv>] [--tsv-may-reuse <out.tsv>]\n", argv[0]);
      return 2;
    }
  }

  if (do_selftest) {
    int rc = runSelfTest(neg_mode);
    if (rc != 0 || (ndirs == 0 && nxnws == 0)) return rc;
  }
  if (ndirs == 0 && nxnws == 0) return runSelfTest(0);

  HashSet seen = {0};
  ScanStats st = {0};

  for (int i = 0; i < ndirs; i++) {
    const char *base = strrchr(dirs[i], '/');
    scanDir(dirs[i], base ? base + 1 : dirs[i], &seen, &st);
  }
  for (int i = 0; i < nxnws; i++) {
    const char *base = strrchr(xnws[i], '/');
    scanXnw(xnws[i], base ? base + 1 : xnws[i], &seen, &st);
  }

  printf("scan_descwords summary:\n");
  printf("  total_records_read:          %llu\n", (unsigned long long)st.total_files);
  printf("  unique_blobs:                %llu\n", (unsigned long long)st.unique_blobs);
  printf("  gpuOpen_ok:                  %llu\n", (unsigned long long)st.open_ok);
  printf("  gpuOpen_err:                 %llu\n", (unsigned long long)st.open_err);
  printf("  io_errors:                   %llu\n", (unsigned long long)st.io_errors);
  printf("  oom_errors:                  %llu\n", (unsigned long long)st.oom_errors);
  printf("  skipped_nonregular:          %llu\n", (unsigned long long)st.skipped_nonregular);
  printf("  precision_losses:            %llu\n", (unsigned long long)st.precision_losses);
  printf("  decode_err_shaders:          %llu\n", (unsigned long long)st.decode_err_shaders);
  printf("  linear_fallback_shaders:     %llu\n", (unsigned long long)st.linear_fallback_shaders);
  printf("  shaders_with_mimg:           %llu\n", (unsigned long long)st.shaders_with_mimg);
  printf("  shaders_without_mimg:        %llu (unanalyzed by T#-anchored scan; w/ s_load_dwordx8+: %llu)\n",
         (unsigned long long)st.shaders_without_mimg, (unsigned long long)st.no_mimg_sloadx8_shaders);
  printf("  total_mimg_ops:              %llu\n", (unsigned long long)st.total_mimg_ops);
  printf("  r128_mimg_ops:               %llu\n", (unsigned long long)st.r128_mimg_ops);
  printf("  bvh_mimg_ops:                %llu\n", (unsigned long long)st.bvh_mimg_ops);
  printf("  indirect_sgpr_with_mimg:     %llu\n", (unsigned long long)st.indirect_sgpr_with_mimg);
  printf("  alias_loads_matched:         %llu\n", (unsigned long long)st.alias_loads_matched);
  printf("  shaders_w0_w3_confirmed:     %llu (sites: %llu)\n",
         (unsigned long long)st.shaders_w03_confirmed, (unsigned long long)st.w03_confirmed_sites);
  printf("  shaders_w4_w7_waterfall:     %llu (sites: %llu) [benign NonUniform eq-cmp]\n",
         (unsigned long long)st.shaders_w47_waterfall, (unsigned long long)st.w47_waterfall_sites);
  printf("  shaders_w4_w7_may_reuse:     %llu (sites: %llu) [non-T# overwrite on alt path, dead to MIMG]\n",
         (unsigned long long)st.shaders_w47_may_reuse, (unsigned long long)st.w47_may_reuse_sites);
  printf("  shaders_w4_w7_unresolved:    %llu (sites: %llu) [correlated-branch, no non-T# overwrite]\n",
         (unsigned long long)st.shaders_w47_unresolved_corr, (unsigned long long)st.w47_unresolved_corr_sites);
  printf("  shaders_w4_w7_confirmed:     %llu (sites: %llu)\n",
         (unsigned long long)st.shaders_w47_confirmed, (unsigned long long)st.w47_confirmed_sites);
  if (st.open_err > 0) {
    printf("  gpuOpen_err_magics:\n");
    for (int i = 0; i < st.nreject_magics; i++)
      printf("    %-28s %llu\n", st.reject_magics[i].label, (unsigned long long)st.reject_magics[i].count);
    if (st.reject_magics_other)
      printf("    %-28s %llu\n", "(other)", (unsigned long long)st.reject_magics_other);
  }

  int tsv_ok = writeFindingsTsv(tsv_path, st.items, st.count, 1);
  if (!tsv_ok) st.io_errors++;
  if (may_reuse_tsv_path) {
    if (!writeFindingsTsv(may_reuse_tsv_path, st.may_reuse_items, st.may_reuse_count, 0))
      st.io_errors++;
  }

  int rc = 0;
  if (st.io_errors > 0 || st.oom_errors > 0) {
    rc = 2;
  } else if (check_clean) {
    if (st.precision_losses > 0 || st.decode_err_shaders > 0) rc = 2;
    else if (st.w47_confirmed_sites > 0 || st.w47_unresolved_corr_sites > 0 ||
             (strict_may && st.w47_may_reuse_sites > 0)) rc = 1;
  }

  hsFree(&seen);
  free(st.items);
  free(st.may_reuse_items);
  return rc;
}
