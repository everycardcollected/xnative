// rt.c: Metal 4 Hardware Raytracing (metal::raytracing::intersection_query) lowering for RDNA2 RayQuery loops.
// Recognizes both:
//   (1) 64-bit single-loop AMD GPURT / DXR inline RayQuery::Proceed() loops (image_bvh64_intersect_ray), and
//   (2) 32-bit two-level wave-coherent TLAS+BLAS RayQuery loops (paired image_bvh_intersect_ray),
// wrapping software BVH4 traversal with a Metal 4 HW RT fast path while sharing each shader's own triangle
// candidate & non-opaque/alpha-test callback blocks unmodified (with wave waterfalling by instance pointer
// whenever the callback reads wave-uniform instance SGPRs), and preserving 100% software fallback whenever
// a TLAS VA is unregistered, any BLAS is missing, or XNATIVE_HW_RT=0.
#include "gpuc.h"
#include "shader.h"

// A lane-mask move: 32 lanes in one register, 64 in a pair.
static int isMaskMov(const C *c, const Inst *i) { return i->row->enc == E_SOP1 && !strcmp(i->row->name, c->wave64 ? "s_mov_b64" : "s_mov_b32"); }
static int doms(const C *c, int a, int b) {
  while (b >= 0 && b != a) {
    if (b == 0) return a == 0;
    b = c->block[b].idom;
  }
  return b == a;
}

static int rtReadsPicture(const C *c, const uint8_t *in, int from, int merge);
// Extract the vaddr VGPR index for operand k of an E_MIMG instruction (handles NSA and contiguous).
static int mimgAddrVgpr(const Inst *i, unsigned k) {
  unsigned nsa = instField(i, 1, 2);
  if (!nsa) return (int)(instField(i, 32, 8) + k);
  if (k == 0) return (int)instField(i, 32, 8);
  unsigned bytes = nsa * 4u;
  if (k - 1u < bytes) return (int)((i->word[2 + (k - 1u) / 4u] >> (8u * ((k - 1u) % 4u))) & 255u);
  return (int)((i->word[2 + (bytes - 1u) / 4u] >> (8u * ((bytes - 1u) % 4u))) & 255u) + (int)(k - bytes);
}

// Read inline const or literal from a 9-bit src0 encoding of an instruction.
static int instSrcImm(const Inst *i, unsigned code, uint32_t *val) {
  if (code == 255u && i->hasLiteral) { *val = i->literal; return 1; }
  if (code >= 128u && code <= 192u) { *val = code - 128u; return 1; }
  if (code >= 193u && code <= 208u) { *val = (uint32_t)(-(int)(code - 192u)); return 1; }
  return 0;
}

static uint32_t bitrev32(uint32_t x) {
  x = ((x & 0x55555555u) << 1) | ((x >> 1) & 0x55555555u);
  x = ((x & 0x33333333u) << 2) | ((x >> 2) & 0x33333333u);
  x = ((x & 0x0f0f0f0fu) << 4) | ((x >> 4) & 0x0f0f0f0fu);
  x = ((x & 0x00ff00ffu) << 8) | ((x >> 8) & 0x00ff00ffu);
  return (x << 16) | (x >> 16);
}

// Follow the leave-arm chain of a block in structure.c's Ramsey order to verify rt_hw_ skips cleanly to target.
static int blockLeaveTarget(const C *c, int u) {
  const Block *bu = &c->block[u];
  if (bu->nnext == 1) return bu->next[0];
  if (bu->nnext != 2) return -1;
  int l0 = c->block[bu->next[0]].rpo <= bu->rpo || c->block[bu->next[0]].merge;
  int l1 = c->block[bu->next[1]].rpo <= bu->rpo || c->block[bu->next[1]].merge;
  if (l0 && !l1) return bu->next[0];
  if (l1 && !l0) return bu->next[1];
  return -1;
}

// The ray's instance mask is in bits 24 to 31 of SGPR s at the loop's test of it (operation k of block u), but the Metal query wants
// it before the loop. The guest may shift it up only right before the test (s_lshl_b32 s, from, 24): before the loop s holds
// something else then. Returns the register to read there and in *low whether the mask is its low byte; -1: not known before the loop.
int rtLeaveTarget(const C *c, int block) { return blockLeaveTarget(c, block); }
static int maskBeforeLoop(const C *c, const uint8_t *inLoop, unsigned s, int u, uint32_t k, int *low) {
  unsigned from = s;
  *low = 0;
  while (k-- > 0u) {
    const Op *o = &c->op[c->block[u].first + k];
    if (!regHas(&o->def, s)) continue;
    uint32_t iv = 0;
    from = instField(&o->i, 0, 8);
    if (o->i.row->enc != E_SOP2 || strcmp(o->i.row->name, "s_lshl_b32") || from >= R_SCC ||
        !instSrcImm(&o->i, instField(&o->i, 8, 8), &iv) || iv != 24u) return -1;
    *low = 1;
    break;
  }
  for (int b = 0; b < c->nblock; b++)
    for (uint32_t n = 0; inLoop[b] && n < c->block[b].count; n++)
      if (regHas(&c->op[c->block[b].first + n].def, from)) return -1;
  return (int)from;
}

// Compute the natural loop body bitmap for a loop header.
static uint8_t *computeLoopBody(const C *c, int hdr) {
  uint8_t *in = calloc((size_t)c->nblock, 1);
  int *q = malloc((size_t)c->nblock * sizeof *q);
  if (!in || !q) { free(in); free(q); return NULL; }
  int qh = 0, qt = 0;
  in[hdr] = 1;
  const Block *bh = &c->block[hdr];
  for (int p = 0; p < bh->nprev; p++) {
    int pr = bh->prev[p];
    if (c->block[pr].rpo >= bh->rpo && !in[pr]) { in[pr] = 1; q[qt++] = pr; }
  }
  while (qh < qt) {
    int u = q[qh++];
    for (int p = 0; p < c->block[u].nprev; p++) {
      int pr = c->block[u].prev[p];
      if (!in[pr]) { in[pr] = 1; q[qt++] = pr; }
    }
  }
  free(q);
  return in;
}

// Find an acyclic forward path (rpo[nx] > rpo[u]) from src to dst inside `allowed`, never entering
// intermediate loop headers, and setting steer[u] on 2-way branches along the path.
static int findSteerPath(const C *c, int src, int dst, const uint8_t *allowed, uint8_t *steer) {
  int *prev = malloc((size_t)c->nblock * sizeof *prev);
  int *q = malloc((size_t)c->nblock * sizeof *q);
  if (!prev || !q) { free(prev); free(q); return 0; }
  for (int i = 0; i < c->nblock; i++) prev[i] = -2;
  int qh = 0, qt = 0;
  prev[src] = -1;
  q[qt++] = src;
  while (qh < qt) {
    int u = q[qh++];
    if (u == dst) break;
    const Block *bu = &c->block[u];
    for (int e = 0; e < bu->nnext; e++) {
      int nx = bu->next[e];
      if (nx < 0 || c->block[nx].rpo <= bu->rpo) continue;
      if (nx != dst && (!allowed[nx] || c->block[nx].header)) continue;
      if (prev[nx] == -2) { prev[nx] = u; q[qt++] = nx; }
    }
  }
  int ok = (prev[dst] != -2);
  if (ok) {
    int cur = dst;
    while (cur != src) {
      int p = prev[cur];
      const Block *bp = &c->block[p];
      if (bp->nnext == 2) steer[p] = (bp->next[0] == cur) ? 1u : 2u;
      cur = p;
    }
  }
  free(prev);
  free(q);
  return ok;
}

// Check if `target` is reachable from `start` strictly within `allowed` (plus `target` itself), avoiding `avoid`.
static int canReachIn(const C *c, int start, int target, int avoid, const uint8_t *allowed) {
  uint8_t *vis = calloc((size_t)c->nblock, 1);
  int *q = malloc((size_t)c->nblock * sizeof *q);
  if (!vis || !q) { free(vis); free(q); return 1; } // conservative on OOM
  int qh = 0, qt = 0, found = 0;
  vis[start] = 1;
  q[qt++] = start;
  while (qh < qt) {
    int u = q[qh++];
    if (u == target) { found = 1; break; }
    const Block *bu = &c->block[u];
    for (int e = 0; e < bu->nnext; e++) {
      int nx = bu->next[e];
      if (nx < 0 || vis[nx]) continue;
      if (nx != target && (!allowed[nx] || nx == avoid)) continue;
      vis[nx] = 1;
      q[qt++] = nx;
    }
  }
  free(vis);
  free(q);
  return found;
}

static inline void vmaskPut(uint64_t m[4], unsigned v) {
  if (v < 256u) m[v >> 6] |= 1ull << (v & 63u);
}
static inline int vmaskHas(const uint64_t m[4], unsigned v) {
  return v < 256u ? (int)((m[v >> 6] >> (v & 63u)) & 1ull) : 0;
}
static inline void vmaskSrc9(uint64_t use[4], unsigned code) {
  if (code >= 256u && code < 512u) vmaskPut(use, code - 256u);
}
static inline void vmaskSrc9_64(uint64_t use[4], unsigned code) {
  if (code >= 256u && code < 512u) {
    vmaskPut(use, code - 256u);
    vmaskPut(use, code - 256u + 1u);
  }
}

static int bufDwordCount(const char *n) {
  if (strstr(n, "x4") || strstr(n, "xyzw")) return 4;
  if (strstr(n, "x3") || strstr(n, "xyz")) return 3;
  if (strstr(n, "x2") || strstr(n, "xy")) return 2;
  return 1;
}

// True if a VOP1/VOP2/VOP3 instruction writes only the low 16 bits of vdst (preserving high 16 bits).
static int has16BitDst(const char *n) {
  if (!strstr(n, "_f16") && !strstr(n, "_u16") && !strstr(n, "_i16") && !strstr(n, "_b16")) return 0;
  if (!strncmp(n, "v_cvt_f32_", 10) || !strncmp(n, "v_cvt_u32_", 10) ||
      !strncmp(n, "v_cvt_i32_", 10) || !strncmp(n, "v_cvt_f64_", 10) ||
      !strncmp(n, "v_cvt_pk", 8) || !strncmp(n, "v_pack_", 7) ||
      strstr(n, "dot") != NULL) return 0;
  return 1;
}

// Sound, conservative VGPR use/def extraction for all RDNA2 encodings/forms.
// Returns 1 if recognized, 0 if unknown (callers MUST reject the loop when 0 is returned!).
static int opVgprUseDef(const Inst *ins, uint64_t use[4], uint64_t def[4]) {
  int e = ins->row->enc;
  const char *n = ins->row->name;
  // Pure scalar encodings never read or write VGPRs.
  if (e == E_SOP1 || e == E_SOP2 || e == E_SOPC || e == E_SOPK || e == E_SOPP || e == E_SMEM) return 1;

  // Handle DPP8 / DPP16 / SDWA forms on VOP1/VOP2/VOPC.
  if (ins->form != FORM_PLAIN) {
    if (e != E_VOP1 && e != E_VOP2 && e != E_VOPC) return 0;
    unsigned s0v = ins->word[1] & 255u;
    if (ins->form == FORM_DPP8 || ins->form == FORM_DPP16) {
      vmaskPut(use, s0v);
    } else if (ins->form == FORM_SDWA) {
      if (!(ins->word[1] >> 23 & 1u)) vmaskPut(use, s0v);
    } else {
      return 0;
    }
    if (e == E_VOP2 || e == E_VOPC) {
      unsigned s1v = instField(ins, 9, 8);
      if (ins->form != FORM_SDWA || !(ins->word[1] >> 31 & 1u)) vmaskPut(use, s1v);
    }
    if (e != E_VOPC) {
      unsigned d = instField(ins, 17, 8);
      // DPP16 row/bank masks and non-DWORD SDWA dst_sel can preserve prior vdst bits.
      int preservesDst = (ins->form != FORM_SDWA) || (((ins->word[1] >> 8) & 7u) != 6u) ||
                         (strstr(n, "fmac") || strstr(n, "mac") || strstr(n, "dot"));
      if (preservesDst) vmaskPut(use, d);
      vmaskPut(def, d);
    }
    return 1;
  }

  if (e == E_VOP1) {
    if (!strcmp(n, "v_nop") || !strcmp(n, "v_clrexcp")) return 1;
    unsigned s0 = instField(ins, 0, 9), d = instField(ins, 17, 8);
    int is64Src = (strstr(n, "_f64") != NULL && strncmp(n, "v_cvt_f64_", 10) != 0) ||
                  (strstr(n, "_b64") != NULL) || (strstr(n, "_u64") != NULL) || (strstr(n, "_i64") != NULL);
    int is64Dst = (!strncmp(n, "v_cvt_f64_", 10)) ||
                  (strstr(n, "_f64") != NULL && strncmp(n, "v_cvt_", 6) != 0 && strcmp(n, "v_frexp_exp_i32_f64") != 0) ||
                  (strstr(n, "_b64") != NULL) || (strstr(n, "_u64") != NULL) || (strstr(n, "_i64") != NULL);
    if (is64Src) vmaskSrc9_64(use, s0);
    else vmaskSrc9(use, s0);
    if (strcmp(n, "v_readfirstlane_b32") != 0) {
      vmaskPut(def, d);
      if (is64Dst) vmaskPut(def, d + 1u);
      if (has16BitDst(n)) vmaskPut(use, d);
    }
    return 1;
  }
  if (e == E_VOP2) {
    unsigned s0 = instField(ins, 0, 9), s1 = instField(ins, 9, 8), d = instField(ins, 17, 8);
    vmaskSrc9(use, s0);
    vmaskPut(use, s1);
    if (strstr(n, "fmac") || strstr(n, "mac") || strstr(n, "dot")) vmaskPut(use, d);
    if (has16BitDst(n)) vmaskPut(use, d);
    vmaskPut(def, d);
    return 1;
  }
  if (e == E_VOPC) {
    unsigned s0 = instField(ins, 0, 9), s1 = instField(ins, 9, 8);
    int is64 = (strstr(n, "_f64") || strstr(n, "_u64") || strstr(n, "_i64") || strstr(n, "_b64"));
    if (is64) { vmaskSrc9_64(use, s0); vmaskPut(use, s1); vmaskPut(use, s1 + 1u); }
    else { vmaskSrc9(use, s0); vmaskPut(use, s1); }
    return 1;
  }
  if (e == E_VOP3) {
    unsigned s0 = instField(ins, 32, 9), s1 = instField(ins, 41, 9), s2 = instField(ins, 50, 9), d = instField(ins, 0, 8);
    int isShift64 = !strcmp(n, "v_lshlrev_b64") || !strcmp(n, "v_lshrrev_b64") || !strcmp(n, "v_ashrrev_i64");
    int isMad64_32 = !strcmp(n, "v_mad_u64_u32") || !strcmp(n, "v_mad_i64_i32");
    int is64Name = (strstr(n, "_f64") || strstr(n, "_u64") || strstr(n, "_i64") || strstr(n, "_b64"));
    if (isShift64) {
      vmaskSrc9(use, s0); vmaskSrc9_64(use, s1);
    } else if (isMad64_32) {
      vmaskSrc9(use, s0); vmaskSrc9(use, s1); vmaskSrc9_64(use, s2);
    } else if (!strcmp(n, "v_ldexp_f64") || !strcmp(n, "v_trig_preop_f64")) {
      vmaskSrc9_64(use, s0); vmaskSrc9(use, s1);
    } else if (!strncmp(n, "v_cvt_f64_", 10)) {
      vmaskSrc9(use, s0);
    } else if (!strncmp(n, "v_cvt_", 6) && strstr(n, "_f64")) {
      vmaskSrc9_64(use, s0);
    } else if (is64Name) {
      vmaskSrc9_64(use, s0); vmaskSrc9_64(use, s1); vmaskSrc9_64(use, s2);
    } else {
      vmaskSrc9(use, s0); vmaskSrc9(use, s1); vmaskSrc9(use, s2);
    }
    if (!strcmp(n, "v_writelane_b32")) {
      vmaskPut(use, d); vmaskPut(def, d);
    } else if (!strstr(n, "cmp") && strcmp(n, "v_readlane_b32") != 0 && strcmp(n, "v_readfirstlane_b32") != 0) {
      int is64Dst = isShift64 || isMad64_32 || !strncmp(n, "v_cvt_f64_", 10) ||
                    (is64Name && strncmp(n, "v_cvt_", 6) != 0 && strcmp(n, "v_frexp_exp_i32_f64") != 0);
      if (strstr(n, "fmac") || strstr(n, "mac") || strstr(n, "dot")) vmaskPut(use, d);
      if (has16BitDst(n)) vmaskPut(use, d);
      vmaskPut(def, d);
      if (is64Dst) vmaskPut(def, d + 1u);
    }
    return 1;
  }
  if (e == E_VOP3P) {
    unsigned s0 = instField(ins, 32, 9), s1 = instField(ins, 41, 9), s2 = instField(ins, 50, 9), d = instField(ins, 0, 8);
    vmaskSrc9(use, s0); vmaskSrc9(use, s1); vmaskSrc9(use, s2);
    if (strstr(n, "fmac") || strstr(n, "mac") || strstr(n, "dot") || strstr(n, "fma")) vmaskPut(use, d);
    vmaskPut(def, d);
    return 1;
  }
  if (e == E_FLAT_GLBL || e == E_FLAT || e == E_FLAT_SCRATCH) {
    unsigned va = instField(ins, 32, 8), vd = instField(ins, 56, 8), sa = instField(ins, 48, 7);
    if (e != E_FLAT_SCRATCH || instField(ins, 14, 1)) vmaskPut(use, va);
    if (e == E_FLAT || (e == E_FLAT_GLBL && sa == R_NULL)) vmaskPut(use, va + 1u);
    int nw = bufDwordCount(n);
    int isD16 = (strstr(n, "d16") != NULL);
    if (strstr(n, "load")) {
      for (int k = 0; k < nw; k++) {
        vmaskPut(def, vd + (unsigned)k);
        if (isD16) vmaskPut(use, vd + (unsigned)k);
      }
    } else if (strstr(n, "atomic")) {
      unsigned vs = instField(ins, 40, 8);
      int sw = strstr(n, "cmpswap") ? (nw * 2) : nw;
      for (int k = 0; k < sw; k++) vmaskPut(use, vs + (unsigned)k);
      if (instField(ins, 16, 1)) for (int k = 0; k < nw; k++) vmaskPut(def, vd + (unsigned)k);
    } else if (strstr(n, "store")) {
      unsigned vs = instField(ins, 40, 8);
      for (int k = 0; k < nw; k++) vmaskPut(use, vs + (unsigned)k);
    } else {
      return 0;
    }
    return 1;
  }
  if (e == E_MUBUF || e == E_MTBUF) {
    if (!strcmp(n, "buffer_gl0_inv") || !strcmp(n, "buffer_gl1_inv") || !strcmp(n, "buffer_wbinvl1")) return 1;
    unsigned va = instField(ins, 32, 8), vd = instField(ins, 40, 8);
    int offen = (int)instField(ins, 12, 1), idxen = (int)instField(ins, 13, 1);
    if (offen || idxen) vmaskPut(use, va);
    if (offen && idxen) vmaskPut(use, va + 1u);
    int nw = bufDwordCount(n);
    int isD16 = (strstr(n, "d16") != NULL);
    if (strstr(n, "load")) {
      int dw = isD16 ? ((nw + 1) / 2) : nw;
      if (dw < 1) dw = 1;
      for (int k = 0; k < dw; k++) {
        vmaskPut(def, vd + (unsigned)k);
        if (isD16) vmaskPut(use, vd + (unsigned)k);
      }
    } else if (strstr(n, "atomic")) {
      int sw = strstr(n, "cmpswap") ? (nw * 2) : nw;
      for (int k = 0; k < sw; k++) vmaskPut(use, vd + (unsigned)k);
      if (instField(ins, 14, 1)) for (int k = 0; k < nw; k++) vmaskPut(def, vd + (unsigned)k);
    } else if (strstr(n, "store")) {
      int dw = isD16 ? ((nw + 1) / 2) : nw;
      if (dw < 1) dw = 1;
      for (int k = 0; k < dw; k++) vmaskPut(use, vd + (unsigned)k);
    } else {
      return 0;
    }
    return 1;
  }
  if (e == E_MIMG) {
    unsigned vd = instField(ins, 40, 8);
    if (!strncmp(n, "image_bvh", 9)) {
      unsigned naddr = !strcmp(n, "image_bvh64_intersect_ray") ? 12u : 11u;
      for (unsigned k = 0; k < naddr; k++) vmaskPut(use, (unsigned)mimgAddrVgpr(ins, k));
      for (unsigned k = 0; k < 4u; k++) vmaskPut(def, vd + k);
    } else {
      unsigned dim = instField(ins, 3, 3);
      unsigned nc = (dim == 0u) ? 1u : (dim == 1u || dim == 4u) ? 2u : 3u;
      unsigned naddr = nc + (strstr(n, "_o") ? 1u : 0u) + (strstr(n, "_b") ? 1u : 0u) +
                       (strstr(n, "_c") ? 1u : 0u) + ((strstr(n, "_l") && !strstr(n, "_lz")) ? 1u : 0u) +
                       (strstr(n, "_d") ? (dim == 2u ? 6u : (dim == 0u || dim == 4u) ? 2u : 4u) : 0u);
      unsigned dmask = instField(ins, 8, 4);
      unsigned nw = 0;
      if (strstr(n, "gather4")) {
        nw = 4u; // gather4 always returns 4 texel samples; dmask picks the single channel to gather.
      } else {
        for (unsigned k = 0; k < 4u; k++) nw += (dmask >> k) & 1u;
        if (!nw) nw = 1u;
      }
      int d16 = (int)instField(ins, 63, 1);
      unsigned dw = d16 ? ((nw + 1u) / 2u) : nw;
      for (unsigned k = 0; k < naddr; k++) vmaskPut(use, (unsigned)mimgAddrVgpr(ins, k));
      if (strstr(n, "store") || strstr(n, "atomic")) {
        for (unsigned k = 0; k < dw; k++) vmaskPut(use, vd + k);
        if (strstr(n, "atomic") && instField(ins, 13, 1)) vmaskPut(def, vd);
      } else {
        for (unsigned k = 0; k < dw; k++) {
          vmaskPut(def, vd + k);
          if (d16) vmaskPut(use, vd + k);
        }
      }
    }
    return 1;
  }
  if (e == E_DS) {
    unsigned va = instField(ins, 32, 8), d0 = instField(ins, 40, 8), d1 = instField(ins, 48, 8), vd = instField(ins, 56, 8);
    vmaskPut(use, va);
    int nw = strstr(n, "b128") ? 4 : strstr(n, "b96") ? 3 : (strstr(n, "b64") || strstr(n, "2_b32") || strstr(n, "2st64_b32")) ? 2 : 1;
    int is2 = (strstr(n, "read2") || strstr(n, "write2"));
    int is2_64 = is2 && strstr(n, "b64");
    if (strstr(n, "write")) {
      if (is2) {
        int w1 = is2_64 ? 2 : 1;
        for (int k = 0; k < w1; k++) { vmaskPut(use, d0 + (unsigned)k); vmaskPut(use, d1 + (unsigned)k); }
      } else {
        for (int k = 0; k < nw; k++) vmaskPut(use, d0 + (unsigned)k);
      }
    } else if (strstr(n, "read")) {
      int rw = is2_64 ? 4 : nw;
      for (int k = 0; k < rw; k++) vmaskPut(def, vd + (unsigned)k);
      if (strstr(n, "_d16")) vmaskPut(use, vd);   // d16: the other half of vd is kept
    } else if (strstr(n, "swizzle")) {
      vmaskPut(def, vd);
    } else if (strstr(n, "permute")) {
      vmaskPut(use, d0);
      vmaskPut(def, vd);
    } else if (strstr(n, "wrxchg") || strstr(n, "cmpst") || strstr(n, "add") || strstr(n, "sub") ||
               strstr(n, "min") || strstr(n, "max") || strstr(n, "and") || strstr(n, "or") ||
               strstr(n, "xor") || strstr(n, "inc") || strstr(n, "dec")) {
      for (int k = 0; k < nw; k++) vmaskPut(use, d0 + (unsigned)k);
      if (strstr(n, "cmpst")) for (int k = 0; k < nw; k++) vmaskPut(use, d1 + (unsigned)k);
      if (strstr(n, "rtn")) for (int k = 0; k < nw; k++) vmaskPut(def, vd + (unsigned)k);
    } else {
      return 0;
    }
    return 1;
  }
  return 0;
}

int rtVgprs(const Inst *ins, uint64_t use[4], uint64_t def[4]) { return opVgprUseDef(ins, use, def); }
int rtDoms(const C *c, int a, int b) { return doms(c, a, b); }
uint8_t *rtLoopBody(const C *c, int hdr) { return computeLoopBody(c, hdr); }

// Compute backward VGPR liveness for all blocks reachable from `root`.
// Returns 1 on success with `vinRoot` filled with upward-exposed VGPR uses at `root`, 0 on OOM or unknown op.
static int computeVgprLiveInAt(const C *c, int root, uint64_t vinRoot[4]) {
  int nb = c->nblock;
  uint8_t *reach = calloc((size_t)nb, 1);
  int *q = malloc((size_t)nb * sizeof *q);
  if (!reach || !q) { free(reach); free(q); return 0; }
  int qh = 0, qt = 0;
  reach[root] = 1; q[qt++] = root;
  while (qh < qt) {
    int u = q[qh++];
    for (int e = 0; e < c->block[u].nnext; e++) {
      int nx = c->block[u].next[e];
      if (nx >= 0 && !reach[nx]) { reach[nx] = 1; q[qt++] = nx; }
    }
  }
  free(q);

  uint64_t (*vin)[4] = calloc((size_t)nb, sizeof *vin);
  uint64_t (*vuse)[4] = calloc((size_t)nb, sizeof *vuse);
  uint64_t (*vdef)[4] = calloc((size_t)nb, sizeof *vdef);
  if (!vin || !vuse || !vdef) { free(reach); free(vin); free(vuse); free(vdef); return 0; }
  for (int b = 0; b < nb; b++) {
    if (!reach[b]) continue;
    for (uint32_t k = 0; k < c->block[b].count; k++) {
      uint64_t tu[4] = {0}, td[4] = {0};
      if (!opVgprUseDef(&c->op[c->block[b].first + k].i, tu, td)) {
        free(reach); free(vin); free(vuse); free(vdef); return 0;
      }
      for (int w = 0; w < 4; w++) {
        vuse[b][w] |= tu[w] & ~vdef[b][w];
        vdef[b][w] |= td[w];
      }
    }
  }
  for (int chg = 1; chg;) {
    chg = 0;
    for (int oi = c->norder - 1; oi >= 0; oi--) {
      int b = c->order[oi];
      if (!reach[b]) continue;
      uint64_t o[4] = {0}, in[4] = {0};
      for (int e = 0; e < c->block[b].nnext; e++) {
        int nx = c->block[b].next[e];
        if (nx >= 0 && reach[nx])
          for (int w = 0; w < 4; w++) o[w] |= vin[nx][w];
      }
      for (int w = 0; w < 4; w++) in[w] = vuse[b][w] | (o[w] & ~vdef[b][w]);
      if (memcmp(in, vin[b], sizeof in)) { memcpy(vin[b], in, sizeof in); chg = 1; }
    }
  }
  memcpy(vinRoot, vin[root], sizeof vin[root]);
  free(reach); free(vin); free(vuse); free(vdef);
  return 1;
}

// Identify dead box-sort sub-CFG inside triMergeBlock (guarded by `0x4u == (v_ntype & 0xeu)` — never taken on HW RT
// since rtEmitTriMerge sets v_ntype = 7u).
static int findBoxSortEntry(const C *c, int triMergeBlock, unsigned ntypeV, const uint8_t *inLoop) {
  const Block *tm = &c->block[triMergeBlock];
  if (tm->nnext != 2) return -1;
  int hasMaskE = 0, hasCmp4 = 0;
  for (uint32_t k = 0; k < tm->count; k++) {
    const Inst *ins = &c->op[tm->first + k].i;
    const char *nm = ins->row->name;
    if (ins->row->enc == E_VOP2 && !strcmp(nm, "v_and_b32") && instField(ins, 9, 8) == ntypeV) {
      uint32_t iv = 0;
      if (instSrcImm(ins, instField(ins, 0, 9), &iv) && iv == 0xeu) hasMaskE = 1;
    }
    if ((ins->row->enc == E_VOPC || ins->row->enc == E_VOP3) && strstr(nm, "cmp") && strstr(nm, "eq_u32")) {
      uint32_t iv = 0;
      unsigned s0 = (ins->row->enc == E_VOPC) ? instField(ins, 0, 9) : instField(ins, 32, 9);
      if (instSrcImm(ins, s0, &iv) && iv == 4u) hasCmp4 = 1;
    }
  }
  if (!hasMaskE || !hasCmp4) return -1;
  int leave = blockLeaveTarget(c, triMergeBlock);
  if (leave < 0) return -1;
  int body = (tm->next[0] == leave) ? tm->next[1] : tm->next[0];
  return (body >= 0 && inLoop[body]) ? body : -1;
}

// ---- 64-bit single-loop RayQuery analyzer (image_bvh64_intersect_ray) ----
static void rtNoteLoop(C *c, int header, int seq) {
  if (!c->rtNative) return;
  if (seq >= RT_LOOPS) refuse(c, "rt-native: more than %d ray loops", RT_LOOPS);
  c->rtHead[seq] = header;
}

static int rtPlain(const Inst *i) {   // no modifiers: neither signs, clamps and factors nor another form
  return i->form == FORM_PLAIN && (i->row->enc != E_VOP3 || (!instField(i, 8, 8) && !instField(i, 59, 5)));
}
static int rtHarmless(const Inst *i) {   // changes registers only, each lane its own
  const int e = i->row->enc;
  if (e == E_SOPP) return !strcmp(i->row->name, "s_nop") || !strcmp(i->row->name, "s_waitcnt") || !strncmp(i->row->name, "s_cbranch", 9);
  return (e == E_SOP1 || e == E_SOP2 || e == E_SOPC || e == E_VOP1 || e == E_VOP2 || e == E_VOP3 || e == E_VOPC) && !strstr(i->row->name, "lane");
}
// The register v with which the program refuses every hit nearer than v ("t < v"), or 256. The ray can then start at v: a hit in front of it is not shown at all, where it would cost a turn of
// the whole group and a second walk through the scene. Proved by running the test on such a hit: t is made from the four result words, "t < v" stays true through every "or" on the way, and with it
// each register the loop still needs keeps its value, the state says "go on", and the rest is written anew for the next hit. Only for a test in one straight block, without memory and without a
// change of the lane mask; v may not change inside the loop.
unsigned rtNearLimit(const C *c, const uint8_t *inLoop, int check, int body, int merge, unsigned tmaxV, unsigned resV, unsigned stateV,
                     const uint64_t liveV[4], const Regs *liveS, const uint64_t freshV[4], const Regs *freshS) {
  if (body < 0 || body == merge || c->block[body].nnext != 1 || c->block[body].next[0] != merge) return 256u;
  const Block *b = &c->block[body], *k0 = &c->block[check];
  for (uint32_t at = 0; at < b->count; at++) {
    const Inst *cmp = &c->op[b->first + at].i;
    const int lt = !strcmp(cmp->row->name, "v_cmp_lt_f32"), gt = !strcmp(cmp->row->name, "v_cmp_gt_f32");
    if ((!lt && !gt) || !rtPlain(cmp)) continue;
    const int wide = cmp->row->enc == E_VOP3;
    const unsigned x = wide ? instField(cmp, 32, 9) : instField(cmp, 0, 9), y = wide ? instField(cmp, 41, 9) : instField(cmp, 9, 8) + 256u;
    if (x < 256u || y < 256u) continue;
    const unsigned t = (lt ? x : y) - 256u, v = (lt ? y : x) - 256u;
    if (v == tmaxV || v == t) continue;
    int ok = 1;
    for (int u = 0; u < c->nblock && ok; u++)
      for (uint32_t k = 0; inLoop[u] && k < c->block[u].count && ok; k++) {
        uint64_t uv[4] = {0}, dv[4] = {0};
        ok = opVgprUseDef(&c->op[c->block[u].first + k].i, uv, dv) && !vmaskHas(dv, v);
      }
    // In front of the block: only the state may be written, and copies of the lane mask, in which a lane without a hit is off, as in any turn that finds it none.
    for (uint32_t k = 0; k < k0->count && ok; k++) {
      uint64_t uv[4] = {0}, dv[4] = {0};
      const Op *op = &c->op[k0->first + k];
      ok = rtHarmless(&op->i) && opVgprUseDef(&op->i, uv, dv);
      for (unsigned r = 0; r < 256u && ok; r++) if (vmaskHas(dv, r) && r != stateV && vmaskHas(liveV, r) && !vmaskHas(freshV, r)) ok = 0;
      for (unsigned r = 0; r <= R_SCC && ok; r++) if (!isMaskMov(c, &op->i) && regHas(&op->def, r) && regHas(liveS, r) && !regHas(freshS, r)) ok = 0;
    }
    Regs yes = {{0}};      // masks that are true for the refused hit
    uint64_t inv[4] = {0}, dist[4] = {0};   // registers with 1 / word 1, and with the distance
    int on = 0;            // the state was set to 3 under such a mask
    for (uint32_t k = 0; k < b->count && ok; k++) {
      const Op *op = &c->op[b->first + k];
      const Inst *i = &op->i;
      const char *n = i->row->name;
      const int e = i->row->enc, plain = rtPlain(i);
      uint64_t uv[4] = {0}, dv[4] = {0};
      if (!rtHarmless(i) || !opVgprUseDef(i, uv, dv) || regHas(&op->def, R_EXEC) || regHas(&op->def, R_EXEC + 1) || vmaskHas(dv, resV) || vmaskHas(dv, resV + 1u)) { ok = 0; break; }
      const unsigned d = e == E_VOP3 ? instField(i, 0, 8) : instField(i, 17, 8);
      const unsigned s0 = e == E_VOP3 ? instField(i, 32, 9) : instField(i, 0, 9), s1 = e == E_VOP3 ? instField(i, 41, 9) : instField(i, 9, 8) + 256u;
      int isInv = 0, isDist = 0, keeps = 0, goes = 0, yesTo = -1;
      if (plain && e == E_VOP1 && !strcmp(n, "v_rcp_f32")) isInv = s0 == 256u + resV + 1u;
      if (plain && (e == E_VOP2 || e == E_VOP3) && (!strcmp(n, "v_mul_legacy_f32") || !strcmp(n, "v_mul_f32")))
        isDist = (s0 >= 256u && vmaskHas(inv, s0 - 256u) && s1 == 256u + resV) || (s1 >= 256u && vmaskHas(inv, s1 - 256u) && s0 == 256u + resV);
      if (k == at) { if (!vmaskHas(dist, t)) { ok = 0; break; } yesTo = wide ? (int)instField(i, 0, 7) : R_VCC; }
      if (e == E_SOP2 && !strcmp(n, c->wave64 ? "s_or_b64" : "s_or_b32") && ((instField(i, 0, 8) < R_SCC && regHas(&yes, instField(i, 0, 8))) || (instField(i, 8, 8) < R_SCC && regHas(&yes, instField(i, 8, 8)))))
        yesTo = (int)instField(i, 16, 7);
      if (plain && !strcmp(n, "v_cndmask_b32")) {
        const unsigned m = e == E_VOP3 ? instField(i, 50, 9) : R_VCC;
        uint32_t three = 0;
        if (m < R_SCC && regHas(&yes, m)) { keeps = s1 == 256u + d; goes = d == stateV && instSrcImm(i, s1, &three) && three == 3u; }
      }
      for (unsigned r = 0; r < 256u; r++) {
        if (!vmaskHas(dv, r)) continue;
        if (r == stateV) on = goes;
        else if (vmaskHas(liveV, r) && !vmaskHas(freshV, r) && !keeps) ok = 0;
        inv[r >> 6] &= ~(1ull << (r & 63u)); dist[r >> 6] &= ~(1ull << (r & 63u));
      }
      if (isInv) vmaskPut(inv, d);
      if (isDist) vmaskPut(dist, d);
      for (unsigned r = 0; r <= R_SCC; r++) if (regHas(&op->def, r) && regHas(liveS, r) && !regHas(freshS, r)) ok = 0;
      for (int w = 0; w < 3; w++) yes.w[w] &= ~op->def.w[w];
      if (yesTo >= 0 && yesTo < R_SCC) regPut(&yes, (unsigned)yesTo);
      if (vmaskHas(dv, tmaxV) && !keeps) ok = 0;
    }
    if (ok && on) return v;
  }
  return 256u;
}

// Ray loops that end with the first accepted hit, whose test can refuse no triangle the ray unit hands out, and of which the program only asks afterwards whether there was a hit.
// The whole loop is then one any-hit question: no candidate, no kept hit, no second search. Each row was read in that shader's own code; words and hash are that code, so a changed
// shader gets the general form. What the row says and the translator can't see: (1) the test refuses only t < 0, t >= tmax and the side the ray is culled by: the first can't come from
// a ray that starts at 0, the second is asked of the ray unit by a limit one step below tmax, the third is the ray's own cull mode with the object's cull and winding bits (exec_kernels.inc
// makes Metal's object options from the same bits). (2) hitV is compared with 0 and nothing else, and no node number is 0. What is checked here for every row: nothing else that the loop
// writes is read after it, except walkV (v0 to v63): what only the walk of the shader's other ray loop reads before it has loaded a node. That walk isn't run, and walkV holds no input of a ray.
static const struct { uint64_t hash; uint32_t words; int loops; uint8_t hitV[2]; uint64_t walkV; } kOnlyHit[] = {
  {0x8ea4b86caa7ff0ddull, 1280u, 2, {7, 7}, 7ull << 21},   // 462ec7020ab5b00a: two shadow rays of the light grid, writes 0 or 1/2
};
// Whether `from` can come to block `to`.
static int rtComesTo(const C *c, int from, int to) {
  uint8_t *seen = calloc((size_t)c->nblock, 1);
  int *stack = malloc(((size_t)c->nblock + 1) * sizeof(int)), sp = 0, yes = 0;
  if (seen && stack) { stack[sp++] = from; seen[from] = 1; }
  while (sp && !yes) {
    const Block *b = &c->block[stack[--sp]];
    for (int e = 0; e < b->nnext; e++) {
      const int n = b->next[e];
      if (n == to) yes = 1;
      if (n >= 0 && !seen[n]) { seen[n] = 1; stack[sp++] = n; }
    }
  }
  free(seen);
  free(stack);
  return yes;
}
static int rtOnlyHit(C *c, const uint8_t *inLoop, int exitBlock, uint64_t rayV, unsigned *hitV) {
  if (!(c->p->forms & SHADER_FORM_RT_ONLY_HIT)) return 0;   // asked for by its row in xn_heavy.h
  const gpuProgram *p = c->p;
  int row = -1;
  for (int i = 0; p->code && i < (int)(sizeof kOnlyHit / sizeof *kOnlyHit); i++) if (p->words == kOnlyHit[i].words) row = i;
  if (row < 0 || (int)c->usesHwRt >= kOnlyHit[row].loops) return 0;
  uint64_t h = 0xcbf29ce484222325ull;
  for (size_t i = 0; i < (size_t)p->words * 4u; i++) h = (h ^ ((const uint8_t *)p->code)[i]) * 0x100000001b3ull;
  if (h != kOnlyHit[row].hash) return 0;
  if (c->usesHwRt && (rayV & kOnlyHit[row].walkV)) refuse(c, "rt-native: a ray reads what the row says only the walk reads");
  const unsigned want = kOnlyHit[row].hitV[c->usesHwRt];
  uint8_t *walk = calloc((size_t)c->nblock, 1);   // blocks of the ray loops
  uint64_t wroteV[4] = {0}, (*vIn)[4] = calloc((size_t)c->nblock, sizeof *vIn);
  Regs wroteS = {{0}}, *sIn = calloc((size_t)c->nblock, sizeof *sIn);
  int ok = vIn && sIn && walk;
  for (int b = 0; ok && b < c->nblock; b++) for (uint32_t k = 0; ok && k < c->block[b].count; k++) {
    const Inst *i = &c->op[c->block[b].first + k].i;
    if (i->row->enc != E_MIMG || strncmp(i->row->name, "image_bvh", 9)) continue;
    int h = b;
    while (h > 0 && !(c->block[h].header && rtComesTo(c, b, h))) h = c->block[h].idom;   // the loop around it
    if (h <= 0) { ok = 0; break; }
    for (int u = 0; u < c->nblock; u++) if (doms(c, h, u) && rtComesTo(c, u, h)) walk[u] = 1;
  }
  for (int changed = 1; ok && changed;) {
    changed = 0;
    for (int u = c->nblock - 1; u >= 0; u--) {
      const Block *b = &c->block[u];
      uint64_t v[4] = {0};
      Regs s = {{0}};
      for (int e = 0; e < b->nnext; e++) {
        for (int w = 0; w < 4; w++) v[w] |= vIn[b->next[e]][w];
        for (int w = 0; w < 3; w++) s.w[w] |= sIn[b->next[e]].w[w];
      }
      for (int o = (int)b->count - 1; ok && o >= 0; o--) {
        const Op *op = &c->op[b->first + o];
        uint64_t use[4] = {0}, def[4] = {0};
        if (!opVgprUseDef(&op->i, use, def)) { ok = 0; break; }
        if (walk && walk[u]) use[0] &= ~kOnlyHit[row].walkV;
        for (int w = 0; w < 4; w++) { if (inLoop[u]) wroteV[w] |= def[w]; v[w] = (v[w] & ~def[w]) | use[w]; }
        for (int w = 0; w < 3; w++) { if (inLoop[u]) wroteS.w[w] |= op->def.w[w]; s.w[w] = (s.w[w] & ~op->def.w[w]) | op->use.w[w]; }
      }
      for (int w = 0; w < 4; w++) if (v[w] & ~vIn[u][w]) { vIn[u][w] |= v[w]; changed = 1; }
      for (int w = 0; w < 3; w++) if (s.w[w] & ~sIn[u].w[w]) { sIn[u].w[w] |= s.w[w]; changed = 1; }
    }
  }
  if (ok) {
    uint64_t only[4] = {0};
    vmaskPut(only, want);
    for (int w = 0; w < 4; w++) if (vIn[exitBlock][w] & wroteV[w] & ~only[w]) ok = 0;
    for (int w = 0; w < 3; w++) if (sIn[exitBlock].w[w] & wroteS.w[w]) ok = 0;
  }
  free(vIn);
  free(sIn);
  free(walk);
  *hitV = want;
  return ok;
}

// The object mask that `limit < word` asks for, where the word's top byte is the object's mask: for limit = 2^n - 1, one of the bits from n up is set. 0: another question.
uint32_t rtMaskAbove(uint32_t limit) { return limit >= 0xffffffu && !(limit & (limit + 1u)) ? ~(limit >> 24) & 0xffu : 0u; }

// The lane mask M that says which lanes go on, for a 64-lane loop without a state register: `s_and_saveexec saved, M` lets exactly the lanes of M into the node test (guard), and the
// loop's end (tail) takes every lane that is not in M out of the loop: mask = saved; t = ~M; saveexec t; left &= ~mask; again if any is left. Nothing behind the guard may write M, so no
// hit ends the search, and a lane goes on if and only if it tested a node. With the ray unit that is: if there was another hit to look at. The mask M is then made anew for each hit.
unsigned rtStateMask(const C *c, const uint8_t *inLoop, int guard, int tail, unsigned savedM) {
  const Block *g = &c->block[guard], *t = &c->block[tail];
  if (!c->wave64 || g->count < 2 || t->count < 2) return R_COUNT;
  const Inst *save = &c->op[g->first + g->count - 2u].i, *br = &c->op[g->first + g->count - 1u].i;
  if (save->row->enc != E_SOP1 || strcmp(save->row->name, "s_and_saveexec_b64") || strcmp(br->row->name, "s_cbranch_execz") || instField(save, 16, 7) != savedM) return R_COUNT;
  const unsigned M = instField(save, 0, 8);
  if (M + 1u >= R_SCC || M == R_EXEC || M == savedM) return R_COUNT;
  int step = 0;          // 1: the mask is saved's, 2: t = ~M, 3: the mask is t's, 4: those lanes are out
  unsigned not = R_COUNT;
  for (uint32_t k = 0; k < t->count; k++) {
    const Op *op = &c->op[t->first + k];
    const Inst *i = &op->i;
    const char *n = i->row->name;
    const int e = i->row->enc, last = k + 1u == t->count;
    if (e == E_SOPP) {
      if (last) { if (step != 4 || strcmp(n, "s_cbranch_scc1")) return R_COUNT; }
      else if (strcmp(n, "s_nop") && strcmp(n, "s_waitcnt")) return R_COUNT;
      continue;
    }
    if (last) return R_COUNT;
    const unsigned d = instField(i, 16, 7), a = instField(i, 0, 8), b = instField(i, 8, 8);
    uint32_t ones = 0;
    if (step == 0 && isMaskMov(c, i) && d == R_EXEC && a == savedM) step = 1;
    else if (step == 1 && e == E_SOP2 && !strcmp(n, "s_xor_b64") && a == M && instSrcImm(i, b, &ones) && ones == 0xffffffffu && d + 1u < R_SCC && d != R_EXEC && d != M) { step = 2; not = d; }
    else if (step == 2 && e == E_SOP1 && !strcmp(n, "s_and_saveexec_b64") && a == not && d != M) step = 3;
    else if (step == 3 && e == E_SOP2 && !strcmp(n, "s_andn2_b64") && a == d && b == R_EXEC && d != M && d != R_EXEC) step = 4;
    else return R_COUNT;
  }
  for (int u = 0; u < c->nblock; u++)
    for (uint32_t k = 0; inLoop[u] && u != guard && doms(c, guard, u) && k < c->block[u].count; k++)
      if (regHas(&c->op[c->block[u].first + k].def, M) || regHas(&c->op[c->block[u].first + k].def, M + 1u)) return R_COUNT;
  return M;
}

static int rtAnalyzeLoop64(C *c, int header, const uint8_t *inLoop, RtLoop *out) {
  if (c->block[header].kind[R_EXEC] == KIND_N) return 0;

  // 1. Find the unique image_bvh64_intersect_ray inside this loop, plus triCheckBlock and backBlock.
  int bvhBlock = -1, nbvh = 0, triCheckBlock = -1, backBlock = -1;
  const Inst *bvhInst = NULL;
  unsigned ntypeV = 256u;
  for (int u = 0; u < c->nblock; u++) {
    if (!inLoop[u]) continue;
    const Block *bu = &c->block[u];
    for (uint32_t k = 0; k < bu->count; k++) {
      const Inst *ins = &c->op[bu->first + k].i;
      const char *nm = ins->row->name;
      if (ins->row->enc == E_MIMG && !strncmp(nm, "image_bvh", 9)) {
        if (strcmp(nm, "image_bvh64_intersect_ray") != 0) return 0;
        bvhBlock = u;
        bvhInst = ins;
        nbvh++;
      }
      // Triangle entry check: v_cmp[x]_gt_u32 4, v_ntype
      if ((ins->row->enc == E_VOPC || ins->row->enc == E_VOP3) &&
          strstr(nm, "cmp") && strstr(nm, "gt_u32")) {
        unsigned s0 = (ins->row->enc == E_VOPC) ? instField(ins, 0, 9) : instField(ins, 32, 9);
        unsigned s1 = (ins->row->enc == E_VOPC) ? instField(ins, 9, 8) : instField(ins, 41, 9);
        uint32_t iv = 0;
        if (instSrcImm(ins, s0, &iv) && iv == 4u) {
          unsigned v = (ins->row->enc == E_VOPC) ? s1 : (s1 >= 256u ? s1 - 256u : 256u);
          if (v < 256u) { triCheckBlock = u; ntypeV = v; }
        }
      }
    }
    for (int e = 0; e < bu->nnext; e++) {
      if (bu->next[e] == header) backBlock = u;
    }
  }
  if (nbvh != 1 || bvhBlock < 0 || !bvhInst || triCheckBlock < 0 || backBlock < 0 || ntypeV >= 256u) return 0;
  if (!c->block[triCheckBlock].merge) return 0;

  // 2. Find triMergeBlock (immediate merge of triCheckBlock) and phase2Block (bvhBlock.idom).
  int phase2Block = c->block[bvhBlock].idom;
  if (phase2Block < 0 || !inLoop[phase2Block] || phase2Block == header) return 0;
  int triMergeBlock = -1;
  const Block *tc = &c->block[triCheckBlock];
  for (int e = 0; e < tc->nnext; e++) {
    int nx = tc->next[e];
    if (nx >= 0 && inLoop[nx] && c->block[nx].merge && c->block[nx].idom == triCheckBlock) {
      triMergeBlock = nx;
    }
  }
  if (triMergeBlock < 0) return 0;

  // Verify Ramsey forward leave-arm chains (strictly increasing RPO, no backedges to header).
  if (blockLeaveTarget(c, header) != phase2Block || c->block[phase2Block].rpo <= c->block[header].rpo) return 0;
  {
    int cur = bvhBlock, steps = 0;
    while (cur != triCheckBlock && steps < 8) {
      int nx = blockLeaveTarget(c, cur);
      if (nx < 0 || !inLoop[nx] || c->block[nx].rpo <= c->block[cur].rpo) return 0;
      cur = nx;
      steps++;
    }
    if (cur != triCheckBlock) return 0;
  }
  int phase2Leave = blockLeaveTarget(c, phase2Block);
  if (phase2Leave < 0 || !inLoop[phase2Leave] || c->block[phase2Leave].rpo <= c->block[phase2Block].rpo) return 0;
  if (c->block[phase2Block].next[0] != bvhBlock && c->block[phase2Block].next[1] != bvhBlock) return 0;

  // 3. Extract image_bvh64_intersect_ray operands (resV, tmaxV, origV[3], dirV[3]).
  unsigned resV = instField(bvhInst, 40, 8);
  int tmaxV = mimgAddrVgpr(bvhInst, 2);
  int ox = mimgAddrVgpr(bvhInst, 3), oy = mimgAddrVgpr(bvhInst, 4), oz = mimgAddrVgpr(bvhInst, 5);
  int dx = mimgAddrVgpr(bvhInst, 6), dy = mimgAddrVgpr(bvhInst, 7), dz = mimgAddrVgpr(bvhInst, 8);
  if (resV + 3u >= 256u || tmaxV < 0 || tmaxV >= 256 || ox < 0 || oy < 0 || oz < 0 || dx < 0 || dy < 0 || dz < 0) return 0;

  // H5: Verify origV[0..2], dirV[0..2], tmaxV all have definitions before the loop header.
  {
    uint64_t preDefV[4] = {0};
    for (uint32_t k = 0; k < c->p->ninit; k++) {
      if (c->p->init[k].vgpr) {
        for (unsigned j = 0; j < c->p->init[k].count; j++) vmaskPut(preDefV, c->p->init[k].reg + j);
      }
    }
    uint8_t *vis = calloc((size_t)c->nblock, 1);
    int *q = malloc((size_t)c->nblock * sizeof *q);
    if (!vis || !q) { free(vis); free(q); return 0; }
    int qh = 0, qt = 0, preOk = 1;
    if (header != 0) { vis[0] = 1; q[qt++] = 0; }
    while (qh < qt && preOk) {
      int u = q[qh++];
      const Block *bu = &c->block[u];
      for (uint32_t k = 0; k < bu->count; k++) {
        uint64_t uv[4] = {0}, dv[4] = {0};
        if (!opVgprUseDef(&c->op[bu->first + k].i, uv, dv)) { preOk = 0; break; }
        for (int w = 0; w < 4; w++) preDefV[w] |= dv[w];
      }
      for (int e = 0; e < bu->nnext; e++) {
        int nx = bu->next[e];
        if (nx >= 0 && nx != header && !vis[nx]) { vis[nx] = 1; q[qt++] = nx; }
      }
    }
    free(vis);
    free(q);
    if (!preOk ||
        !vmaskHas(preDefV, (unsigned)ox) || !vmaskHas(preDefV, (unsigned)oy) || !vmaskHas(preDefV, (unsigned)oz) ||
        !vmaskHas(preDefV, (unsigned)dx) || !vmaskHas(preDefV, (unsigned)dy) || !vmaskHas(preDefV, (unsigned)dz) ||
        !vmaskHas(preDefV, (unsigned)tmaxV)) {
      return 0;
    }
  }

  // 4. Find curNodeV in bvhBlock: `v_and_b32 v_ntype, 7, v_curNode`
  unsigned curNodeV = 256u;
  const Block *bb = &c->block[bvhBlock];
  for (uint32_t k = 0; k < bb->count; k++) {
    const Inst *ins = &c->op[bb->first + k].i;
    if (ins->row->enc == E_VOP2 && !strcmp(ins->row->name, "v_and_b32") && instField(ins, 17, 8) == ntypeV) {
      uint32_t iv = 0;
      if (instSrcImm(ins, instField(ins, 0, 9), &iv) && iv == 7u) {
        curNodeV = instField(ins, 9, 8);
      }
    }
  }
  if (curNodeV >= 256u) return 0;

  // 5. Find metaW0V (all 4 words), instNodeV, triNodeV in bvhBlock's non-box successor.
  int metaBlock = (bb->next[0] == blockLeaveTarget(c, bvhBlock)) ? bb->next[1] : bb->next[0];
  unsigned metaW0V = 256u, instNodeV = 256u, triNodeV = 256u;
  int hasInstNode = 0, hasTriNode = 0, metaWords = 1;
  if (metaBlock >= 0 && inLoop[metaBlock]) {
    const Block *mb = &c->block[metaBlock];
    for (uint32_t k = 0; k < mb->count; k++) {
      const Inst *ins = &c->op[mb->first + k].i;
      const char *nm = ins->row->name;
      if (ins->row->enc == E_FLAT_GLBL && !strcmp(nm, "global_load_dwordx4")) {
        metaW0V = instField(ins, 56, 8);
        metaWords = 4;
      }
      if ((ins->row->enc == E_VOP2 || ins->row->enc == E_VOP3) && !strcmp(nm, "v_cndmask_b32")) {
        unsigned dst = (ins->row->enc == E_VOP2) ? instField(ins, 17, 8) : instField(ins, 0, 8);
        unsigned s0  = (ins->row->enc == E_VOP2) ? instField(ins, 0, 9)  : instField(ins, 32, 9);
        unsigned s1  = (ins->row->enc == E_VOP2) ? instField(ins, 9, 8)  : instField(ins, 41, 9);
        unsigned v0  = (s0 >= 256u && s0 < 512u) ? (s0 - 256u) : 256u;
        unsigned v1  = (ins->row->enc == E_VOP2) ? s1 : ((s1 >= 256u && s1 < 512u) ? (s1 - 256u) : 256u);
        if (v0 == dst && v1 == curNodeV && dst != curNodeV) { instNodeV = dst; hasInstNode = 1; }
        if (v1 == dst && v0 == curNodeV && dst != curNodeV) { triNodeV = dst; hasTriNode = 1; }
      }
    }
  }
  if (metaW0V + (unsigned)metaWords > 256u) return 0;

  // 6. Find instBlock (block right before triCheckBlock on leave chain) and extract mask, rayCull, opacity flags.
  int instBlock = c->block[triCheckBlock].idom;
  if (instBlock < 0 || !inLoop[instBlock]) return 0;
  int maskKind = -1;
  uint32_t maskVal = 0xffu;
  int maskBlock = 0;
  uint32_t maskAt = 0;
  int forceOpaque = 0, forceNonOpaque = 0, rayCull = 0, hasRayCull = 0;
  for (int u = 0; u < c->nblock; u++) {
    if (!inLoop[u] || !doms(c, instBlock, u) || doms(c, triCheckBlock, u)) continue;
    const Block *bu = &c->block[u];
    for (uint32_t k = 0; k < bu->count; k++) {
      const Inst *ins = &c->op[bu->first + k].i;
      const char *nm = ins->row->name;
      if (maskKind < 0) {
        if (ins->row->enc == E_VOP2 && !strcmp(nm, "v_and_b32") && instField(ins, 9, 8) == metaW0V) {
          unsigned s0 = instField(ins, 0, 9);
          uint32_t iv = 0;
          if (instSrcImm(ins, s0, &iv) && (iv & 0xff000000u)) {
            maskKind = 0; maskVal = (iv >> 24) & 0xffu;
          } else if (s0 < R_SCC) {
            maskKind = 1; maskVal = s0; maskBlock = u; maskAt = k;
          }
        } else if ((ins->row->enc == E_VOPC || ins->row->enc == E_VOP3) && strstr(nm, "cmp") && strstr(nm, "lt_u32")) {
          unsigned s0 = (ins->row->enc == E_VOPC) ? instField(ins, 0, 9) : instField(ins, 32, 9);
          unsigned s1 = (ins->row->enc == E_VOPC) ? instField(ins, 9, 8) : instField(ins, 41, 9);
          unsigned v1 = (ins->row->enc == E_VOPC) ? s1 : (s1 >= 256u ? s1 - 256u : 256u);
          uint32_t iv = 0;
          if (v1 == metaW0V && instSrcImm(ins, s0, &iv) && iv == 0xffffffu) {
            maskKind = 0; maskVal = 0xffu;
          } else if (c->rtNative && v1 == metaW0V && instSrcImm(ins, s0, &iv) && rtMaskAbove(iv)) {
            maskKind = 0; maskVal = rtMaskAbove(iv);
          }
        } else if (ins->row->enc == E_VOP2 && !strcmp(nm, "v_lshrrev_b32") && instField(ins, 9, 8) == metaW0V) {
          uint32_t iv = 0;
          if (instSrcImm(ins, instField(ins, 0, 9), &iv) && iv >= 24u && iv <= 31u) {
            maskKind = 0; maskVal = 1u << (iv - 24u);
          }
        }
      }
      if ((ins->row->enc == E_VOP2 || ins->row->enc == E_VOP3) && !strcmp(nm, "v_mul_i32_i24")) {
        unsigned s0 = (ins->row->enc == E_VOP2) ? instField(ins, 0, 9) : instField(ins, 32, 9);
        uint32_t iv = 0;
        if (instSrcImm(ins, s0, &iv) && (iv == 0u || iv == 1u || iv == 0xffffffffu)) {
          rayCull = (iv == 1u) ? 1 : (iv == 0xffffffffu) ? -1 : 0;
          hasRayCull = 1;
        }
      }
      if (ins->row->enc == E_VOP3 && !strcmp(nm, "v_and_or_b32")) {
        uint32_t i1 = 0, i2 = 0;
        if (instSrcImm(ins, instField(ins, 41, 9), &i1) && i1 == 3u &&
            instSrcImm(ins, instField(ins, 50, 9), &i2)) {
          if (i2 == 8u) forceNonOpaque = 1;
          else if (i2 == 4u) forceOpaque = 1;
        }
      }
    }
  }
  if (maskKind < 0) return 0;
  int maskLow = 0;
  if (maskKind == 1 && c->rtNative) {   // the other texts keep the fault: their cached versions have it too, and nothing runs them
    const int from = maskBeforeLoop(c, inLoop, maskVal, maskBlock, maskAt, &maskLow);
    if (from < 0) return 0;
    maskVal = (uint32_t)from;
  }
  if (maskKind == 1 && (maskVal >= R_SCC || c->block[header].kind[maskVal] == KIND_M)) return 0;

  // 7. Extract triEntryM and flagsV.
  unsigned triEntryM = R_COUNT;
  for (uint32_t k = 0; k < tc->count; k++) {
    const Inst *ins = &c->op[tc->first + k].i;
    if (isMaskMov(c, ins) && instField(ins, 16, 7) == R_EXEC) {
      unsigned s0 = instField(ins, 0, 8);
      if (s0 < R_SCC) { triEntryM = s0; break; }
    }
  }
  if (triEntryM >= R_SCC) return 0;

  unsigned flagsV = 256u;
  int hasFlags = 0;
  int triBody = (tc->next[0] == triMergeBlock) ? tc->next[1] : tc->next[0];
  if (triBody >= 0 && inLoop[triBody]) {
    const Block *tb = &c->block[triBody];
    for (uint32_t k = 0; k < tb->count; k++) {
      const Inst *ins = &c->op[tb->first + k].i;
      if (ins->row->enc == E_VOP3 && !strcmp(ins->row->name, "v_bfe_i32")) {
        unsigned s0 = instField(ins, 32, 9);
        uint32_t i1 = 0, i2 = 0;
        if (s0 >= 256u && s0 < 512u &&
            instSrcImm(ins, instField(ins, 41, 9), &i1) && i1 == 2u &&
            instSrcImm(ins, instField(ins, 50, 9), &i2) && i2 == 2u) {
          flagsV = s0 - 256u;
          hasFlags = 1;
          break;
        }
      }
    }
  }

  // 8. Extract stateV and savedM from the loop tail / backedge block, and verify loop exits (H5).
  unsigned stateV = 256u, savedM = R_COUNT;
  int stateCmpBlock = -1;
  int tailBlk = phase2Leave;
  for (int pass = 0; pass < 2; pass++) {
    int u = pass == 0 ? tailBlk : backBlock;
    if (u < 0 || !inLoop[u]) continue;
    if (pass == 1 && u == tailBlk) continue;
    const Block *bu = &c->block[u];
    for (uint32_t k = 0; k < bu->count; k++) {
      const Inst *ins = &c->op[bu->first + k].i;
      const char *nm = ins->row->name;
      if (savedM >= R_SCC && isMaskMov(c, ins) && instField(ins, 16, 7) == R_EXEC) {
        unsigned s0 = instField(ins, 0, 8);
        if (s0 < R_SCC) savedM = s0;
      }
      if ((ins->row->enc == E_VOPC || ins->row->enc == E_VOP3) &&
          strstr(nm, "cmp") && strstr(nm, "ne_u32")) {
        unsigned s0 = (ins->row->enc == E_VOPC) ? instField(ins, 0, 9) : instField(ins, 32, 9);
        unsigned s1 = (ins->row->enc == E_VOPC) ? instField(ins, 9, 8) : instField(ins, 41, 9);
        uint32_t iv = 0;
        if (instSrcImm(ins, s0, &iv) && iv == 3u) {
          unsigned v = (ins->row->enc == E_VOPC) ? s1 : (s1 >= 256u ? s1 - 256u : 256u);
          if (v < 256u) {
            if (stateV >= 256u) stateV = v;
            if (v == stateV) stateCmpBlock = u;
          }
        }
      }
    }
  }
  unsigned stateM = R_COUNT;
  if (c->rtNative && stateV >= 256u && savedM < R_SCC && (stateM = rtStateMask(c, inLoop, phase2Block, phase2Leave, savedM)) < R_COUNT) stateCmpBlock = phase2Leave;
  if ((stateV >= 256u && stateM >= R_COUNT) || savedM >= R_SCC || stateCmpBlock < 0) return 0;
  int exitBlock = -1;
  {
    int hasExit = 0;
    for (int u = 0; u < c->nblock; u++) {
      if (!inLoop[u]) continue;
      const Block *bu = &c->block[u];
      for (int e = 0; e < bu->nnext; e++) {
        int t = bu->next[e];
        if (t >= 0 && !inLoop[t]) {
          if (u != stateCmpBlock) return 0;
          if (exitBlock >= 0 && exitBlock != t) return 0;
          exitBlock = t;
          hasExit = 1;
        }
      }
    }
    if (!hasExit || exitBlock < 0) return 0;
  }

  // 8b. Distinguish closest-hit vs ACCEPT_FIRST_HIT_AND_END_SEARCH loops.
  int stateResetAfterMerge = 0, triSetsState03 = 0;
  for (int u = 0; u < c->nblock; u++) {
    if (!inLoop[u]) continue;
    const Block *bu = &c->block[u];
    if (doms(c, triMergeBlock, u) && u != phase2Leave && u != backBlock) {
      for (uint32_t k = 0; k < bu->count; k++) {
        const Inst *ins = &c->op[bu->first + k].i;
        if (ins->row->enc == E_VOP1 && !strcmp(ins->row->name, "v_mov_b32") && instField(ins, 17, 8) == stateV) {
          uint32_t iv = 0;
          if (instSrcImm(ins, instField(ins, 0, 9), &iv) && iv == 3u) stateResetAfterMerge = 1;
        }
      }
    }
    if (triBody >= 0 && doms(c, triBody, u) && !doms(c, triMergeBlock, u)) {
      for (uint32_t k = 0; k < bu->count; k++) {
        const Inst *ins = &c->op[bu->first + k].i;
        if (ins->row->enc == E_VOP3 && !strcmp(ins->row->name, "v_cndmask_b32") && instField(ins, 0, 8) == stateV) {
          uint32_t i0 = 0, i1 = 0;
          if (instSrcImm(ins, instField(ins, 32, 9), &i0) && instSrcImm(ins, instField(ins, 41, 9), &i1) &&
              ((i0 == 0u && i1 == 3u) || (c->rtNative && i0 == 3u && i1 == 0u))) {   // which way round is only how the test asks; the text looks at the state itself
            triSetsState03 = 1;
          }
        }
      }
    }
  }
  if (!stateResetAfterMerge && !triSetsState03 && stateM >= R_COUNT) return 0;
  int acceptFirstHit = (!stateResetAfterMerge && triSetsState03) ? 1 : 0;

  // 8c. Detect loop-timeout sentinel VGPR in phase2Block (`v_cndmask_b32 v_timeout, 0, -1, vcc`).
  unsigned timeoutV = 256u;
  int hasTimeout = 0;
  {
    const Block *p2 = &c->block[phase2Block];
    for (uint32_t k = 0; k < p2->count; k++) {
      const Inst *ins = &c->op[p2->first + k].i;
      if (ins->row->enc == E_VOP3 && !strcmp(ins->row->name, "v_cndmask_b32")) {
        uint32_t i0 = 0, i1 = 0;
        if (instSrcImm(ins, instField(ins, 32, 9), &i0) && i0 == 0u &&
            instSrcImm(ins, instField(ins, 41, 9), &i1) && i1 == 0xffffffffu) {
          timeoutV = instField(ins, 0, 8);
          hasTimeout = 1;
        }
      }
    }
  }

  // 8d. Detect per-lane loop iteration watchdog VGPR in header:
  //     `s_add_i32 s_cnt, s_cnt, 1` followed by `v_mov_b32 v_iter, s_cnt` (read after loop for step budget / timeout).
  unsigned iterV = 256u;
  int hasIter = 0;
  {
    const Block *hb = &c->block[header];
    unsigned cntS = R_COUNT;
    for (uint32_t k = 0; k < hb->count; k++) {
      const Inst *ins = &c->op[hb->first + k].i;
      const char *nm = ins->row->name;
      if (ins->row->enc == E_SOP2 && (!strcmp(nm, "s_add_i32") || !strcmp(nm, "s_add_u32"))) {
        unsigned dst = instField(ins, 16, 7);
        unsigned s0 = instField(ins, 0, 8), s1 = instField(ins, 8, 8);
        uint32_t iv0 = 0, iv1 = 0;
        if (dst < R_SCC &&
            ((s0 == dst && instSrcImm(ins, s1, &iv1) && iv1 == 1u) ||
             (s1 == dst && instSrcImm(ins, s0, &iv0) && iv0 == 1u))) {
          cntS = dst;
        }
      } else if (cntS < R_SCC && ins->row->enc == E_VOP1 && !strcmp(nm, "v_mov_b32")) {
        if (instField(ins, 0, 9) == cntS) {
          iterV = instField(ins, 17, 8);
          hasIter = 1;
        }
      }
    }
  }

  // 9. Find loop-invariant TLAS base SGPR pair (s_tlasLo, s_tlasHi) in preheader dominator chain.
  Regs loopDef = {{0}};
  for (int u = 0; u < c->nblock; u++) {
    if (!inLoop[u]) continue;
    const Block *bu = &c->block[u];
    for (uint32_t k = 0; k < bu->count; k++)
      for (int w = 0; w < 3; w++) loopDef.w[w] |= c->op[bu->first + k].def.w[w];
  }
  unsigned tlasLoS = R_COUNT, tlasHiS = R_COUNT;
  int curDom = c->block[header].idom;
  for (int depth = 0; depth < 4 && curDom >= 0 && (tlasLoS >= R_SCC || tlasHiS >= R_SCC); depth++) {
    const Block *db = &c->block[curDom];
    for (uint32_t k = db->count; k-- > 0;) {
      const Inst *ins = &c->op[db->first + k].i;
      if (ins->row->enc == E_SOP2 && !strcmp(ins->row->name, "s_and_b32")) {
        unsigned dst = instField(ins, 16, 7);
        uint32_t iv0 = 0, iv1 = 0;
        int ok0 = instSrcImm(ins, instField(ins, 0, 8), &iv0);
        int ok1 = instSrcImm(ins, instField(ins, 8, 8), &iv1);
        uint32_t iv = ok0 ? iv0 : (ok1 ? iv1 : 0u);
        if ((ok0 || ok1) && dst < R_SCC && !regHas(&loopDef, dst)) {
          if (iv == 0xffffff00u && tlasLoS >= R_SCC) tlasLoS = dst;
          else if (iv == 0xffu && tlasHiS >= R_SCC) tlasHiS = dst;
        }
      }
    }
    if (curDom == 0) break;
    curDom = c->block[curDom].idom;
  }
  if (tlasLoS >= R_SCC || tlasHiS >= R_SCC) return 0;
  if (c->block[header].kind[tlasLoS] == KIND_M || c->block[header].kind[tlasHiS] == KIND_M) return 0;

  // 10. Mark Phase 1/2 blocks skipped on HW RT path, and verify loop-exit edges only come from tail/backBlock.
  uint8_t *p12 = calloc((size_t)c->nblock, 1);
  if (!p12) return 0;
  for (int u = 0; u < c->nblock; u++) {
    if (!inLoop[u]) continue;
    if (doms(c, triCheckBlock, u)) continue;
    if (doms(c, phase2Leave, u)) continue;
    for (int e = 0; e < c->block[u].nnext; e++) {
      if (!inLoop[c->block[u].next[e]]) { free(p12); return 0; }
    }
    p12[u] = 1;
  }

  // H5: Walk every forced leave target from every block in phase12Blocks and verify soundness.
  for (int u = 0; u < c->nblock; u++) {
    if (!p12[u]) continue;
    const Block *bu = &c->block[u];
    if (bu->nnext == 0) { free(p12); return 0; }
    int lt = blockLeaveTarget(c, u);
    if (bu->nnext == 2 && lt >= 0) {
      if (!inLoop[lt] || lt == header) { free(p12); return 0; }
      if (!p12[lt] && lt != phase2Block && lt != triCheckBlock && lt != phase2Leave) { free(p12); return 0; }
    }
    if (bu->nnext == 1) {
      int nx = bu->next[0];
      if (!inLoop[nx] || nx == header) { free(p12); return 0; }
      if (!p12[nx] && nx != phase2Block && nx != triCheckBlock && nx != phase2Leave) { free(p12); return 0; }
    }
  }

  // C1: Exact VGPR + SGPR backward liveness verification over the HW-RT-reachable region.
  int boxSortEntry = findBoxSortEntry(c, triMergeBlock, ntypeV, inLoop);
  uint8_t *c1Region = calloc((size_t)c->nblock, 1);
  int *rq = malloc((size_t)c->nblock * sizeof *rq);
  if (!c1Region || !rq) { free(c1Region); free(rq); free(p12); return 0; }
  for (int u = 0; u < c->nblock; u++) {
    if (inLoop[u] && !p12[u] && !(boxSortEntry >= 0 && doms(c, boxSortEntry, u))) c1Region[u] = 1;
  }
  {
    int rqh = 0, rqt = 0;
    if (!inLoop[exitBlock] && !c->block[exitBlock].header) {
      c1Region[exitBlock] = 1;
      rq[rqt++] = exitBlock;
    }
    while (rqh < rqt) {
      int u = rq[rqh++];
      const Block *bu = &c->block[u];
      for (int e = 0; e < bu->nnext; e++) {
        int nx = bu->next[e];
        if (nx >= 0 && !inLoop[nx] && !c1Region[nx] && !c->block[nx].header && doms(c, exitBlock, nx)) {
          c1Region[nx] = 1;
          rq[rqt++] = nx;
        }
      }
    }
  }
  free(rq);

  uint64_t p12DefV[4] = {0};
  Regs p12DefS = {{0}};
  for (int u = 0; u < c->nblock; u++) {
    if (!p12[u]) continue;
    const Block *bu = &c->block[u];
    for (uint32_t k = 0; k < bu->count; k++) {
      uint64_t uv[4] = {0}, dv[4] = {0};
      if (!opVgprUseDef(&c->op[bu->first + k].i, uv, dv)) { free(c1Region); free(p12); return 0; }
      for (int w = 0; w < 4; w++) p12DefV[w] |= dv[w];
      for (int w = 0; w < 3; w++) p12DefS.w[w] |= c->op[bu->first + k].def.w[w];
    }
  }

  uint64_t (*vIn)[4] = calloc((size_t)c->nblock, sizeof *vIn);
  Regs *sIn = calloc((size_t)c->nblock, sizeof *sIn);
  if (!vIn || !sIn) { free(vIn); free(sIn); free(c1Region); free(p12); return 0; }
  for (int changed = 1; changed;) {
    changed = 0;
    for (int k = c->norder - 1; k >= 0; k--) {
      int u = c->order[k];
      if (!c1Region[u]) continue;
      const Block *bu = &c->block[u];
      uint64_t vl[4] = {0};
      Regs sl = {{0}};
      for (int e = 0; e < bu->nnext; e++) {
        int nx = bu->next[e];
        if (nx < 0 || !c1Region[nx]) continue;
        for (int w = 0; w < 4; w++) vl[w] |= vIn[nx][w];
        for (int w = 0; w < 3; w++) sl.w[w] |= sIn[nx].w[w];
      }
      for (int o = (int)bu->count - 1; o >= 0; o--) {
        const Op *op = &c->op[bu->first + o];
        uint64_t uv[4] = {0}, dv[4] = {0};
        if (!opVgprUseDef(&op->i, uv, dv)) { free(vIn); free(sIn); free(c1Region); free(p12); return 0; }
        for (int w = 0; w < 4; w++) vl[w] = (vl[w] & ~dv[w]) | uv[w];
        for (int w = 0; w < 3; w++) sl.w[w] = (sl.w[w] & ~op->def.w[w]) | op->use.w[w];
      }
      for (int w = 0; w < 4; w++) { if (vl[w] != vIn[u][w]) { vIn[u][w] = vl[w]; changed = 1; } }
      for (int w = 0; w < 3; w++) { if (sl.w[w] != sIn[u].w[w]) { sIn[u].w[w] = sl.w[w]; changed = 1; } }
    }
  }

  uint64_t rebuiltV[4] = {0};
  for (unsigned k = 0; k < 4u; k++) vmaskPut(rebuiltV, resV + k);
  for (unsigned k = 0; k < (unsigned)metaWords; k++) vmaskPut(rebuiltV, metaW0V + k);
  vmaskPut(rebuiltV, ntypeV);
  vmaskPut(rebuiltV, curNodeV);
  if (stateV < 256u) vmaskPut(rebuiltV, stateV);
  if (hasInstNode) vmaskPut(rebuiltV, instNodeV);
  if (hasTriNode)  vmaskPut(rebuiltV, triNodeV);
  if (hasFlags)    vmaskPut(rebuiltV, flagsV);
  if (hasTimeout)  vmaskPut(rebuiltV, timeoutV);
  if (hasIter)     vmaskPut(rebuiltV, iterV);
  vmaskPut(rebuiltV, (unsigned)ox); vmaskPut(rebuiltV, (unsigned)oy); vmaskPut(rebuiltV, (unsigned)oz);
  vmaskPut(rebuiltV, (unsigned)dx); vmaskPut(rebuiltV, (unsigned)dy); vmaskPut(rebuiltV, (unsigned)dz);

  Regs rebuiltS = {{0}};
  regPut(&rebuiltS, triEntryM);
  regPut(&rebuiltS, savedM);
  if (c->wave64) { regPut(&rebuiltS, triEntryM + 1u); regPut(&rebuiltS, savedM + 1u); }
  if (stateM < R_COUNT) { regPut(&rebuiltS, stateM); regPut(&rebuiltS, stateM + 1u); }
  regPut(&rebuiltS, R_EXEC);
  regPut(&rebuiltS, R_EXEC + 1);
  regPut(&rebuiltS, R_VCC);
  regPut(&rebuiltS, R_VCC + 1);
  regPut(&rebuiltS, R_SCC);

  int leak = 0;
  for (int w = 0; w < 4; w++) {
    uint64_t liveAtEntry = vIn[triCheckBlock][w] | vIn[phase2Leave][w];
    if ((p12DefV[w] & liveAtEntry) & ~rebuiltV[w]) leak = 1;
  }
  for (int w = 0; w < 3; w++) {
    uint64_t liveAtEntry = sIn[triCheckBlock].w[w] | sIn[phase2Leave].w[w];
    if ((p12DefS.w[w] & liveAtEntry) & ~rebuiltS.w[w]) leak = 1;
  }
  const unsigned tminV = leak || !c->rtNative ? 256u
    : rtNearLimit(c, inLoop, triCheckBlock, triBody, triMergeBlock, (unsigned)tmaxV, resV, stateV, vIn[triMergeBlock], &sIn[triMergeBlock], rebuiltV, &rebuiltS);
  free(vIn);
  free(sIn);
  free(c1Region);
  if (leak) { free(p12); return 0; }

  out->id = ++c->label;
  out->is32 = 0;
  out->header = header;
  out->innerHeader = -1;
  out->postMerge = -1;
  out->phase2Block = phase2Block;
  out->bvhBlock = bvhBlock;
  out->instBlock = instBlock;
  out->triCheckBlock = triCheckBlock;
  out->triMergeBlock = triMergeBlock;
  out->backBlock = backBlock;
  out->phase12Blocks = p12;
  out->tlasLoS = tlasLoS;
  out->tlasHiS = tlasHiS;
  out->origV[0] = (unsigned)ox; out->origV[1] = (unsigned)oy; out->origV[2] = (unsigned)oz;
  out->dirV[0]  = (unsigned)dx; out->dirV[1]  = (unsigned)dy; out->dirV[2]  = (unsigned)dz;
  out->tmaxV = (unsigned)tmaxV;
  out->tminV = tminV;
  out->hasTminV = tminV < 256u;
  out->resV = resV;
  out->ntypeV = ntypeV;
  out->curNodeV = curNodeV;
  out->instNodeV = instNodeV;
  out->triNodeV = triNodeV;
  out->metaW0V = metaW0V;
  out->metaWords = metaWords;
  out->metaComp = 0;
  out->flagsV = flagsV;
  out->stateV = stateV;
  out->timeoutV = timeoutV;
  out->iterV = iterV;
  out->hasInstNode = hasInstNode;
  out->hasTriNode = hasTriNode;
  out->hasFlags = hasFlags;
  out->hasTimeout = hasTimeout;
  out->hasIter = hasIter;
  out->hasRayCull = hasRayCull;
  out->forceOpaque = forceOpaque;
  out->forceNonOpaque = forceNonOpaque;
  out->acceptFirstHit = acceptFirstHit;
  out->oneByOne = c->rtNative && ((c->p->forms & SHADER_FORM_RT_ALL) || (acceptFirstHit && triBody >= 0 && ((c->p->forms & SHADER_FORM_RT_ONE_BY_ONE) || rtReadsPicture(c, inLoop, triBody, triMergeBlock))));
  out->rayCull = rayCull;
  out->hasStateM = stateM < R_COUNT;
  out->stateM = stateM;
  out->triEntryM = triEntryM;
  out->savedM = savedM;
  out->maskKind = maskKind;
  out->maskVal = maskVal;
  out->maskLow = maskLow;
  uint64_t rayV[4] = {0};
  const int ray[] = {(int)ox, (int)oy, (int)oz, (int)dx, (int)dy, (int)dz, (int)tmaxV};
  for (int k = 0; k < 7; k++) vmaskPut(rayV, (unsigned)ray[k]);
  if (c->rtNative && acceptFirstHit && tminV >= 256u && !hasTimeout && !hasIter && !forceNonOpaque && rtOnlyHit(c, inLoop, exitBlock, rayV[0], &out->hitV) &&
      (out->steer = calloc((size_t)c->nblock, 1))) {
    out->onlyHit = 1;
    for (int u = 0; u < c->nblock; u++) if (inLoop[u]) p12[u] = 1;   // nothing of the loop is run
    out->steer[stateCmpBlock] = c->block[stateCmpBlock].next[0] == exitBlock ? 1 : 2;
  }
  out->seq = (int)c->usesHwRt++;
  if (out->onlyHit) c->onlyHits |= 1u << (out->seq & 31);
  rtNoteLoop(c, header, out->seq);
  c->usesBvh = 1;
  c->usesMemory = 1;
  c->anyMask = 1;
  c->crossLane = 1;
  return 1;
}

// ---- 32-bit two-level wave-coherent TLAS+BLAS RayQuery analyzer (paired image_bvh_intersect_ray) ----
// A 32-bit ray loop runs the hit test once for each different object among the lanes that have a hit, because the program keeps the object's number, offset and flags in scalars. In our text a
// scalar is a variable of each lane, so every lane can test its own hit at once, each with its own object's scalars, if nothing in the test looks at other lanes. Proved here for the blocks
// from check up to merge:
//  - they run forward only, branch only over blocks that no lane needs, and write no memory;
//  - each scalar is followed as a number (made from numbers only) or as a set of lanes (made from comparisons and the lane mask, by "and", "or", "and not", copies). A number made from a set of lanes, or a
//    set from a number, ends the proof. So does the use of a register that got different values on two ways to a block: of two objects one may have skipped a block the other needs;
//  - the lane mask gets wider only from a set made in this test, in a block that every way from the making of its widest part leads through;
//  - "the first lane's value" is taken only of a register made in the same block from the object's scalars and constants alone (also through memory), since the mask last widened: there each lane's own is the same;
//  - no number the test makes is needed after it or by its next turn.
// from: the object's own scalars.
enum { LT_NUM, LT_SET, LT_ZERO, LT_BAD };
typedef struct { uint8_t cls[R_COUNT]; int id[R_COUNT], at[R_COUNT]; } LaneState;
static int rtReaches(const C *c, const uint8_t *in, int from, int to, int without) {   // a way through the test that avoids a block
  if (from == without) return 0;
  if (from == to) return 1;
  if (!in[from]) return 0;
  for (int e = 0; e < c->block[from].nnext; e++) if (rtReaches(c, in, c->block[from].next[e], to, without)) return 1;
  return 0;
}
static int rtLaneOp(const C *c, const uint8_t *in, int merge, int u, const Op *op, int id, LaneState *z, uint64_t obj[4]) {
  const Inst *i = &op->i;
  const char *n = i->row->name;
  const int e = i->row->enc;
  uint64_t uv[4] = {0}, dv[4] = {0};
  if (!opVgprUseDef(i, uv, dv)) return 0;
  const int writesExec = regHas(&op->def, R_EXEC) || regHas(&op->def, R_EXEC + 1);
  uint8_t to = LT_NUM, scc = LT_NUM;
  int objOnly = 0, widens = 0, origin = u;   // origin: the block whose lanes a set can hold at most
  if (e == E_SOPP) return !strcmp(n, "s_nop") || !strcmp(n, "s_waitcnt") || !strcmp(n, "s_cbranch_execz") || !strcmp(n, "s_branch") || !strcmp(n, "s_clause") || !strcmp(n, "s_inst_prefetch");
  if (e == E_SOP1 || e == E_SOP2 || e == E_SOPC || e == E_SOPK) {
    if (strstr(n, "pc_") || strstr(n, "movrel") || strstr(n, "wqm") || strstr(n, "quad") || strstr(n, "wrexec") || strstr(n, "reg_") || strstr(n, "call") || strstr(n, "subvector")) return 0;
    const int nsrc = e == E_SOP2 || e == E_SOPC ? 2 : e == E_SOP1 ? 1 : 0, sel = !strcmp(n, "s_cselect_b32"), save = !strcmp(n, "s_and_saveexec_b32");
    int sets = save;
    for (int k = 0; k < nsrc; k++) { const unsigned r = instField(i, k * 8u, 8); if (r == R_EXEC || (r < R_COUNT && r != R_SCC && z->cls[r] == LT_SET)) sets = 1; }
    if (sets) {
      const int join = e == E_SOP2 && (!strcmp(n, "s_and_b32") || !strcmp(n, "s_or_b32") || !strcmp(n, "s_andn2_b32"));
      if (!join && !sel && !save && strcmp(n, "s_mov_b32")) return 0;
      int withExec = save;
      for (int k = 0; k < nsrc; k++) {
        const unsigned r = instField(i, k * 8u, 8);
        uint32_t iv = 1;
        if (r == R_EXEC) { if (k == 0 || strcmp(n, "s_andn2_b32")) withExec |= join; continue; }
        if (r >= R_SCC) { if (!instSrcImm(i, r, &iv) || iv) return 0; continue; }
        if (z->cls[r] != LT_SET && z->cls[r] != LT_ZERO) return 0;
        if (z->cls[r] == LT_SET && !(k == 1 && !strcmp(n, "s_andn2_b32")) && origin >= 0 && (z->at[r] < 0 || c->block[z->at[r]].rpo < c->block[origin].rpo)) origin = z->at[r];
      }
      if (withExec && strcmp(n, "s_or_b32")) origin = u;
      if (sel && z->cls[R_SCC] != LT_NUM) return 0;
      if (writesExec && !(withExec && strcmp(n, "s_or_b32"))) {
        widens = 1;
        for (int k = 0; k < nsrc; k++) {
          const unsigned r = instField(i, k * 8u, 8);
          if (r < R_SCC && r != R_EXEC && z->cls[r] == LT_SET && (z->at[r] < 0 || (z->at[r] != u && rtReaches(c, in, z->at[r], merge, u)))) return 0;
        }
      }
      to = LT_SET; scc = LT_BAD;
    } else {
      if (writesExec || strstr(n, "saveexec")) return 0;
      for (unsigned r = 0; r < R_COUNT; r++) if (regHas(&op->use, r) && (r == R_EXEC || r == R_EXEC + 1 || (z->cls[r] != LT_NUM && z->cls[r] != LT_ZERO))) return 0;
      uint32_t iv = 1;
      if (!strcmp(n, "s_mov_b32") && instSrcImm(i, instField(i, 0, 8), &iv) && !iv) to = LT_ZERO;
    }
  } else if (e == E_VOP1 || e == E_VOP2 || e == E_VOP3 || e == E_VOPC) {
    const int first = !strcmp(n, "v_readfirstlane_b32"), v3 = e == E_VOP3;
    const int part = i->form == FORM_SDWA;   // bytes and halves of vector registers
    if ((i->form != FORM_PLAIN && !part) || (part && (strstr(n, "cndmask") || strstr(n, "_co_ci_") || first || (i->word[1] >> 23 & 1u) || ((e == E_VOP2 || e == E_VOPC) && i->word[1] >> 31))) || (strstr(n, "lane") && !first) || strstr(n, "mbcnt") || strstr(n, "rel") || strstr(n, "interp") || strstr(n, "swap")) return 0;
    const int byMask = strstr(n, "cndmask") || strstr(n, "_co_ci_") || strstr(n, "div_fmas");
    const unsigned mask = !byMask ? R_COUNT : v3 && !strstr(n, "div_fmas") ? instField(i, 50, 9) : R_VCC;
    if (byMask && (mask >= R_EXEC || (z->cls[mask] != LT_SET && z->cls[mask] != LT_ZERO))) return 0;
    const unsigned s[3] = {v3 ? instField(i, 32, 9) : instField(i, 0, 9), v3 ? instField(i, 41, 9) : 256u, v3 && !byMask ? instField(i, 50, 9) : 256u};
    for (int k = 0; k < 3; k++) if (s[k] == R_EXEC || s[k] == R_EXEC + 1 || (byMask && s[k] == mask)) return 0;
    for (unsigned r = 0; r < R_COUNT; r++) if (regHas(&op->use, r) && r != mask && r != R_EXEC && r != R_EXEC + 1 && z->cls[r] != LT_NUM && z->cls[r] != LT_ZERO) return 0;
    objOnly = !byMask;
    for (int w = 0; w < 4; w++) if (uv[w] & ~obj[w]) objOnly = 0;
    if (first) { if (!objOnly) return 0; }
    else {
      if (writesExec && strncmp(n, "v_cmpx", 6)) return 0;
      to = LT_SET;
    }
  } else if (e == E_SMEM || e == E_FLAT_GLBL || e == E_MUBUF || e == E_MTBUF || e == E_MIMG) {
    if (!strstr(n, "load") && !(e == E_MIMG && !strncmp(n, "image_sample", 12) && (strstr(n, "_lz") || strstr(n, "_l_") || !strcmp(n, "image_sample_l")))) return 0;
    if (strstr(n, "store") || strstr(n, "atomic") || strstr(n, "lds") || strstr(n, "bvh") || strstr(n, "scratch") || writesExec) return 0;
    for (unsigned r = 0; r < R_COUNT; r++) if (regHas(&op->use, r) && r != R_EXEC && r != R_EXEC + 1 && z->cls[r] != LT_NUM && z->cls[r] != LT_ZERO) return 0;
    objOnly = e == E_FLAT_GLBL && !strncmp(n, "global_load_dword", 17);
    for (int w = 0; w < 4; w++) if (uv[w] & ~obj[w]) objOnly = 0;
  } else return 0;
  if (widens) memset(obj, 0, 4 * sizeof *obj);
  for (int w = 0; w < 4; w++) obj[w] = objOnly ? obj[w] | dv[w] : obj[w] & ~dv[w];
  for (unsigned r = 0; r < R_COUNT; r++) if (regHas(&op->def, r)) { z->cls[r] = r == R_SCC ? scc : to; z->id[r] = id; z->at[r] = origin; }
  return 1;
}
int rtLaneTest(const C *c, int check, int merge, const Regs *from) {
  if (c->wave64 || c->p->stage != GPU_COMPUTE) return 0;
  uint8_t *in = calloc((size_t)c->nblock, 1), *known = calloc((size_t)c->nblock, 1);
  LaneState *at = calloc((size_t)c->nblock, sizeof *at);
  int ok = in && known && at;
  for (int u = 0; ok && u < c->nblock; u++) in[u] = doms(c, check, u) && !doms(c, merge, u);
  if (ok) {
    known[check] = 1;
    for (unsigned r = 0; r < R_COUNT; r++) { at[check].cls[r] = c->block[check].kind[r] == KIND_M ? LT_SET : LT_NUM; at[check].id[r] = -1; at[check].at[r] = -1; }
    at[check].cls[R_VCC] = at[check].cls[R_VCC + 1] = at[check].cls[R_SCC] = LT_BAD;
  }
  for (int o = 0; ok && o < c->norder; o++) {
    const int u = c->order[o];
    if (!in[u]) continue;
    const Block *b = &c->block[u];
    if (!known[u]) { ok = 0; break; }
    LaneState z = at[u];
    uint64_t obj[4] = {0};
    for (uint32_t k = 0; ok && k < b->count; k++) {
      const Op *op = &c->op[b->first + k];
      ok = rtLaneOp(c, in, merge, u, op, (int)(b->first + k), &z, obj);
      for (unsigned r = 0; ok && r < R_COUNT; r++)
        if (regHas(&op->def, r) && r != R_EXEC && r != R_EXEC + 1 && (regHas(from, r) || regHas(&c->block[check].in, r))) ok = 0;   // the next turn would find it changed
    }
    for (int e = 0; ok && e < b->nnext; e++) {
      const int nx = b->next[e];
      if (nx < 0 || (nx != merge && !in[nx]) || c->block[nx].rpo <= b->rpo) { ok = 0; break; }
      if (!known[nx]) { at[nx] = z; known[nx] = 1; continue; }
      for (unsigned r = 0; r < R_COUNT; r++) if (at[nx].id[r] != z.id[r]) { at[nx].cls[r] = LT_BAD; at[nx].id[r] = -2 - nx; }
    }
  }
  if (ok) ok = known[merge];
  for (unsigned r = 0; ok && r < R_COUNT; r++)
    if (r != R_EXEC && r != R_EXEC + 1 && at[merge].id[r] != -1 && regHas(&c->block[merge].in, r) && at[merge].cls[r] != LT_SET) ok = 0;
  free(in); free(known); free(at);
  return ok;
}
int rtLaneBlock(const C *c) {   // the block being written tests hits lane by lane
  const RtLoop *rt = (const RtLoop *)c->rtLoop;
  return rt && rt->laneWise && doms(c, rt->triCheckBlock, c->cur) && !doms(c, rt->triMergeBlock, c->cur);
}

static int rtAnalyzeLoop32(C *c, int header, const uint8_t *inOuter, RtLoop *out) {
  // M4: R_EXEC must be available as a lane mask at header entry.
  if (c->block[header].kind[R_EXEC] == KIND_N) return 0;

  // 1. Locate the two image_bvh_intersect_ray blocks: outer TLAS (smaller RPO, non-header) and inner BLAS (header).
  int bvhB[2] = {-1, -1}, nbvh = 0;
  const Inst *bvhI[2] = {NULL, NULL};
  for (int u = 0; u < c->nblock; u++) {
    if (!inOuter[u]) continue;
    const Block *bu = &c->block[u];
    for (uint32_t k = 0; k < bu->count; k++) {
      const Inst *ins = &c->op[bu->first + k].i;
      if (ins->row->enc == E_MIMG && !strncmp(ins->row->name, "image_bvh", 9)) {
        if (strcmp(ins->row->name, "image_bvh_intersect_ray") != 0 || nbvh >= 2) return 0;
        bvhB[nbvh] = u;
        bvhI[nbvh] = ins;
        nbvh++;
      }
    }
  }
  if (nbvh != 2) return 0;
  int swap = (c->block[bvhB[0]].rpo > c->block[bvhB[1]].rpo);
  int tlasBlock = bvhB[swap ? 1 : 0];
  int innerHeader = bvhB[swap ? 0 : 1];
  const Inst *tlasInst = bvhI[swap ? 1 : 0];
  const Inst *blasInst = bvhI[swap ? 0 : 1];
  if (c->block[tlasBlock].header || !c->block[innerHeader].header) return 0;
  if (!doms(c, header, innerHeader)) return 0;

  // 2. Compute inner loop body and verify strict nesting inside inOuter.
  uint8_t *inInner = computeLoopBody(c, innerHeader);
  if (!inInner) return 0;
  uint8_t *outerOnly = calloc((size_t)c->nblock, 1);
  if (!outerOnly) { free(inInner); return 0; }
  for (int u = 0; u < c->nblock; u++) {
    if (inInner[u] && !inOuter[u]) { free(inInner); free(outerOnly); return 0; }
    outerOnly[u] = (uint8_t)(inOuter[u] && !inInner[u]);
  }
  if (inInner[tlasBlock]) { free(inInner); free(outerOnly); return 0; }

  // M9: Reject if any loop header in outerOnly (other than `header`) precedes innerHeader or can reach `innerHeader`
  // inside outerOnly without taking the outer back-edge to `header`.
  // (Post-inner LDS stack-pop sub-loops are strictly after innerHeader, unreachable on rt_hw_, and wrapped in !rt_hw_.)
  for (int u = 0; u < c->nblock; u++) {
    if (outerOnly[u] && u != header && c->block[u].header) {
      if (c->block[u].rpo < c->block[innerHeader].rpo || canReachIn(c, u, innerHeader, header, outerOnly)) {
        free(inInner); free(outerOnly); return 0;
      }
    }
  }

  // 3. Verify outer loop exit structure: no merge child of header outside inOuter, and all exits reach one merge postMerge.
  for (int y = 0; y < c->nblock; y++) {
    if (!inOuter[y] && c->block[y].merge && c->block[y].idom == header) {
      free(inInner); free(outerOnly); return 0;
    }
  }
  int postMerge = -1;
  for (int u = 0; u < c->nblock; u++) {
    if (!inOuter[u]) continue;
    for (int e = 0; e < c->block[u].nnext; e++) {
      int ex = c->block[u].next[e];
      if (inOuter[ex]) continue;
      int tgt = ex;
      const Block *eb = &c->block[ex];
      if (eb->nnext == 1 && eb->count <= 1) {
        if (eb->count == 0 ||
            !strcmp(c->op[eb->first].i.row->name, "s_branch") ||
            !strcmp(c->op[eb->first].i.row->name, "s_nop")) {
          tgt = eb->next[0];
        }
      }
      if (tgt < 0 || inOuter[tgt] || doms(c, header, tgt)) { free(inInner); free(outerOnly); return 0; }
      if (postMerge < 0) postMerge = tgt;
      else if (postMerge != tgt) { free(inInner); free(outerOnly); return 0; }
    }
  }
  // H2: postMerge must be a merge block strictly outside header (guaranteed on Ramsey frame stack at header exit).
  if (postMerge < 0 || !c->block[postMerge].merge) { free(inInner); free(outerOnly); return 0; }

  // L4: Verify no SGPR (including R_SCC) other than R_EXEC is defined in outer loop and live into postMerge.
  Regs outerDefS = {{0}};
  for (int u = 0; u < c->nblock; u++) {
    if (!inOuter[u]) continue;
    for (uint32_t k = 0; k < c->block[u].count; k++)
      for (int w = 0; w < 3; w++) outerDefS.w[w] |= c->op[c->block[u].first + k].def.w[w];
  }
  for (unsigned r = 0; r <= R_SCC; r++) {
    if (r == R_EXEC || r == R_EXEC + 1) continue;
    if (regHas(&outerDefS, r) && regHas(&c->block[postMerge].in, r)) {
      free(inInner); free(outerOnly); return 0;
    }
  }
  // M3 (exit): Any loop-invariant SGPR live into postMerge must agree in kind with header (or be KIND_BOTH at header).
  for (unsigned r = 0; r < R_SCC; r++) {
    if (r == R_EXEC || r == R_EXEC + 1) continue;
    if (!regHas(&outerDefS, r) && regHas(&c->block[postMerge].in, r)) {
      uint8_t kh = c->block[header].kind[r], kp = c->block[postMerge].kind[r];
      if (kh != kp && kh != KIND_BOTH) { free(inInner); free(outerOnly); return 0; }
    }
  }

  // 4. Extract TLAS ray operands, tlasBaseS, instNodeS (from tlasBlock), activeMaskS & iterV (from header).
  int tlasNodeV = mimgAddrVgpr(tlasInst, 0);
  int tmaxV = mimgAddrVgpr(tlasInst, 1);
  int ox = mimgAddrVgpr(tlasInst, 2), oy = mimgAddrVgpr(tlasInst, 3), oz = mimgAddrVgpr(tlasInst, 4);
  int dx = mimgAddrVgpr(tlasInst, 5), dy = mimgAddrVgpr(tlasInst, 6), dz = mimgAddrVgpr(tlasInst, 7);
  if (tlasNodeV < 0 || tmaxV < 0 || ox < 0 || oy < 0 || oz < 0 || dx < 0 || dy < 0 || dz < 0) {
    free(inInner); free(outerOnly); return 0;
  }

  // M1 + L5: Resolve orig[0..2] and dir[0..2]: either a pre-loop VGPR (not modified in header, tlasBlock before
  // tlasInst, or anywhere in inInner), or a loop-invariant pre-loop SGPR copied via `v_mov_b32 v_dst, s_src` in tlasBlock.
  unsigned origR[3] = {(unsigned)ox, (unsigned)oy, (unsigned)oz};
  unsigned dirR[3]  = {(unsigned)dx, (unsigned)dy, (unsigned)dz};
  uint8_t origS[3] = {0, 0, 0}, dirS[3] = {0, 0, 0};
  {
    uint64_t defHdr[4] = {0}, defTlasOther[4] = {0}, defInner[4] = {0};
    unsigned tlasMovS[256];
    uint8_t tlasMovOk[256] = {0};
    for (int k = 0; k < 256; k++) tlasMovS[k] = R_COUNT;
    const Block *hb0 = &c->block[header];
    for (uint32_t k = 0; k < hb0->count; k++) {
      uint64_t tu[4] = {0}, td[4] = {0};
      if (!opVgprUseDef(&c->op[hb0->first + k].i, tu, td)) { free(inInner); free(outerOnly); return 0; }
      for (int w = 0; w < 4; w++) defHdr[w] |= td[w];
    }
    const Block *tb0 = &c->block[tlasBlock];
    for (uint32_t k = 0; k < tb0->count; k++) {
      const Inst *ins = &c->op[tb0->first + k].i;
      if (ins == tlasInst) break;
      if (ins->row->enc == E_VOP1 && !strcmp(ins->row->name, "v_mov_b32") && ins->form == FORM_PLAIN) {
        unsigned dst = instField(ins, 17, 8), s0 = instField(ins, 0, 9);
        if (s0 < R_SCC && !regHas(&outerDefS, s0) && regHas(&c->block[header].in, s0) && c->block[header].kind[s0] != KIND_M) {
          tlasMovS[dst] = s0; tlasMovOk[dst] = 1;
          continue;
        }
      }
      uint64_t tu[4] = {0}, td[4] = {0};
      if (!opVgprUseDef(ins, tu, td)) { free(inInner); free(outerOnly); return 0; }
      for (int w = 0; w < 4; w++) defTlasOther[w] |= td[w];
      for (unsigned v = 0; v < 256u; v++) if (vmaskHas(td, v)) tlasMovOk[v] = 0;
    }
    for (int u = 0; u < c->nblock; u++) {
      if (!inInner[u]) continue;
      for (uint32_t k = 0; k < c->block[u].count; k++) {
        uint64_t tu[4] = {0}, td[4] = {0};
        if (!opVgprUseDef(&c->op[c->block[u].first + k].i, tu, td)) { free(inInner); free(outerOnly); return 0; }
        for (int w = 0; w < 4; w++) defInner[w] |= td[w];
      }
    }
    for (int k = 0; k < 3; k++) {
      if (tlasMovOk[origR[k]]) { origR[k] = tlasMovS[origR[k]]; origS[k] = 1; }
      else if (vmaskHas(defHdr, origR[k]) || vmaskHas(defTlasOther, origR[k]) || vmaskHas(defInner, origR[k])) {
        free(inInner); free(outerOnly); return 0;
      }
      if (tlasMovOk[dirR[k]]) { dirR[k] = tlasMovS[dirR[k]]; dirS[k] = 1; }
      else if (vmaskHas(defHdr, dirR[k]) || vmaskHas(defTlasOther, dirR[k]) || vmaskHas(defInner, dirR[k])) {
        free(inInner); free(outerOnly); return 0;
      }
    }
  }

  unsigned tlasRs = instField(tlasInst, 48, 5) * 4u;
  unsigned tlasBaseS = R_COUNT, instNodeS = R_COUNT;
  {
    const Block *tb = &c->block[tlasBlock];
    for (uint32_t k = 0; k < tb->count; k++) {
      const Inst *ins = &c->op[tb->first + k].i;
      if (ins->row->enc == E_SOP1 && !strcmp(ins->row->name, "s_mov_b32") && instField(ins, 16, 7) == tlasRs) {
        unsigned s0 = instField(ins, 0, 8);
        if (s0 < R_SCC) tlasBaseS = s0;
      }
      if (ins->row->enc == E_VOP1 && !strcmp(ins->row->name, "v_mov_b32") && instField(ins, 17, 8) == (unsigned)tlasNodeV) {
        unsigned s0 = instField(ins, 0, 9);
        if (s0 < R_SCC) instNodeS = s0;
      }
    }
  }

  // M7: Match activeMaskS uniquely by verifying its VGPR operand is a lane bit (`v_lshlrev_b32 v, lane, 1` or `v_bfm`).
  unsigned activeMaskS = R_COUNT, timeoutV = 256u;
  int hasTimeout = 0, activeMatches = 0;
  {
    const Block *hb = &c->block[header];
    uint64_t laneBitMask[4] = {0};
    for (uint32_t k = 0; k < hb->count; k++) {
      const Inst *ins = &c->op[hb->first + k].i;
      const char *nm = ins->row->name;
      if ((ins->row->enc == E_VOP2 || ins->row->enc == E_VOP3) && !strcmp(nm, "v_lshlrev_b32")) {
        unsigned dst = (ins->row->enc == E_VOP2) ? instField(ins, 17, 8) : instField(ins, 0, 8);
        unsigned s1  = (ins->row->enc == E_VOP2) ? (256u + instField(ins, 9, 8)) : instField(ins, 41, 9);
        uint32_t iv = 0;
        if (instSrcImm(ins, s1, &iv) && iv == 1u) vmaskPut(laneBitMask, dst);
      } else if (ins->row->enc == E_VOP3 && !strcmp(nm, "v_bfm_b32")) {
        uint32_t iv = 0;
        if (instSrcImm(ins, instField(ins, 32, 9), &iv) && iv == 1u) vmaskPut(laneBitMask, instField(ins, 0, 8));
      }
      if (ins->row->enc == E_VOP2 && !strcmp(nm, "v_and_b32")) {
        unsigned s0 = instField(ins, 0, 9), v1 = instField(ins, 9, 8);
        if (s0 < R_SCC && vmaskHas(laneBitMask, v1)) {
          activeMaskS = s0;
          activeMatches++;
        }
      }
      if (ins->row->enc == E_VOP2 && !strcmp(nm, "v_add_nc_u32")) {
        uint32_t iv = 0;
        if (instSrcImm(ins, instField(ins, 0, 9), &iv) && iv == 1u &&
            instField(ins, 17, 8) == instField(ins, 9, 8)) {
          timeoutV = instField(ins, 17, 8);
          hasTimeout = 1;
        }
      }
    }
  }
  if (tlasBaseS >= R_SCC || instNodeS >= R_SCC || activeMatches != 1 || activeMaskS >= R_SCC) {
    free(inInner); free(outerOnly); return 0;
  }
  if (!regHas(&c->block[header].in, tlasBaseS) || c->block[header].kind[tlasBaseS] == KIND_M ||
      !regHas(&c->block[header].in, activeMaskS) || c->block[header].kind[activeMaskS] == KIND_M) {
    free(inInner); free(outerOnly); return 0;
  }

  // 5. Extract metaW0S and instOffLoS/HiS from the block right after tlasBlock (L3: verify shrDst+1 == 0 before s_lshl_b64).
  if (c->block[tlasBlock].nnext < 1) { free(inInner); free(outerOnly); return 0; }
  int tlasAfter = c->block[tlasBlock].next[0];
  if (tlasAfter < 0 || !outerOnly[tlasAfter]) { free(inInner); free(outerOnly); return 0; }
  unsigned metaW0S = R_COUNT, instOffLoS = R_COUNT, instOffHiS = R_COUNT;
  {
    const Block *ab = &c->block[tlasAfter];
    unsigned shrDst = R_COUNT;
    int shrHiZero = 0;
    for (uint32_t k = 0; k < ab->count; k++) {
      const Inst *ins = &c->op[ab->first + k].i;
      if (ins->row->enc == E_SMEM && !strcmp(ins->row->name, "s_load_dwordx4")) {
        metaW0S = instField(ins, 6, 7);
      }
      if (ins->row->enc == E_SOP2 && !strcmp(ins->row->name, "s_lshr_b32")) {
        uint32_t iv = 0;
        if (instField(ins, 0, 8) == instNodeS && instSrcImm(ins, instField(ins, 8, 8), &iv) && iv == 3u) {
          shrDst = instField(ins, 16, 7);
          shrHiZero = 0;
        }
      }
      if (shrDst < R_SCC && (shrDst & 1u) == 0u && ins->row->enc == E_SOP1 &&
          !strcmp(ins->row->name, "s_mov_b32") && instField(ins, 16, 7) == shrDst + 1u) {
        uint32_t iv = 0;
        if (instSrcImm(ins, instField(ins, 0, 8), &iv) && iv == 0u) shrHiZero = 1;
      }
      if (ins->row->enc == E_SOP2 && !strcmp(ins->row->name, "s_lshl_b64")) {
        uint32_t iv = 0;
        if (shrDst < R_SCC && shrHiZero && instField(ins, 0, 8) == shrDst &&
            instSrcImm(ins, instField(ins, 8, 8), &iv) && iv == 6u) {
          instOffLoS = instField(ins, 16, 7);
          instOffHiS = instOffLoS + 1u;
        }
      }
    }
  }
  if (metaW0S >= R_SCC) { free(inInner); free(outerOnly); return 0; }

  // 6. Extract instance mask (M8), rayCull (H3: reject dynamic cull!), forceOpaque/forceNonOpaque from outerOnly blocks.
  int maskKind = -1;
  uint32_t maskVal = 0xffu;
  int rayCull = 0, hasRayCull = 0, forceOpaque = 0, forceNonOpaque = 0;
  for (int u = 0; u < c->nblock; u++) {
    if (!outerOnly[u] || !doms(c, u, innerHeader) || u == header || u == tlasBlock || u == tlasAfter) continue;
    const Block *bu = &c->block[u];
    uint32_t brevVal[R_SCC] = {0};
    uint8_t brevOk[R_SCC] = {0};
    unsigned lshrDst = R_COUNT;
    uint32_t lshrShift = 0;
    unsigned cullTmpV = 256u;
    for (uint32_t k = 0; k < bu->count; k++) {
      const Inst *ins = &c->op[bu->first + k].i;
      const char *nm = ins->row->name;
      if (ins->row->enc == E_SOP1 && !strcmp(nm, "s_brev_b32")) {
        uint32_t iv = 0;
        unsigned dst = instField(ins, 16, 7);
        if (dst < R_SCC && instSrcImm(ins, instField(ins, 0, 8), &iv)) {
          brevVal[dst] = bitrev32(iv);
          brevOk[dst] = 1;
        }
      }
      if (maskKind < 0) {
        // M8: consume s_lshr_b32 metaW0S, 24+k via s_and_b32 / s_bitcmp1_b32
        if (lshrDst < R_SCC) {
          if (ins->row->enc == E_SOP2 && !strcmp(nm, "s_and_b32")) {
            unsigned s0 = instField(ins, 0, 8), s1 = instField(ins, 8, 8);
            uint32_t iv = 0;
            if ((s0 == lshrDst && instSrcImm(ins, s1, &iv)) || (s1 == lshrDst && instSrcImm(ins, s0, &iv))) {
              uint32_t mv = (iv << (lshrShift - 24u)) & 0xffu;
              if (mv != 0u) { maskKind = 0; maskVal = mv; }
              lshrDst = R_COUNT;
            }
          } else if (ins->row->enc == E_SOPC && !strcmp(nm, "s_bitcmp1_b32")) {
            uint32_t iv = 0;
            if (instField(ins, 0, 8) == lshrDst && instSrcImm(ins, instField(ins, 8, 8), &iv) && iv == 0u) {
              maskKind = 0; maskVal = 1u << (lshrShift - 24u);
              lshrDst = R_COUNT;
            }
          }
        }
        if (maskKind < 0) {
          if (ins->row->enc == E_SOP2 && !strcmp(nm, "s_and_b32")) {
            unsigned s0 = instField(ins, 0, 8), s1 = instField(ins, 8, 8);
            uint32_t iv = 0;
            if (s0 == metaW0S && instSrcImm(ins, s1, &iv) && (iv & 0xff000000u)) {
              maskKind = 0; maskVal = (iv >> 24) & 0xffu;
            } else if (s1 == metaW0S && instSrcImm(ins, s0, &iv) && (iv & 0xff000000u)) {
              maskKind = 0; maskVal = (iv >> 24) & 0xffu;
            } else if (s0 == metaW0S && s1 < R_SCC && !regHas(&outerDefS, s1) && regHas(&c->block[header].in, s1)) {
              maskKind = 1; maskVal = s1;
            } else if (s1 == metaW0S && s0 < R_SCC && !regHas(&outerDefS, s0) && regHas(&c->block[header].in, s0)) {
              maskKind = 1; maskVal = s0;
            }
          } else if (ins->row->enc == E_SOP2 && !strcmp(nm, "s_lshr_b32")) {
            uint32_t iv = 0;
            if (instField(ins, 0, 8) == metaW0S && instSrcImm(ins, instField(ins, 8, 8), &iv) && iv >= 24u && iv <= 31u) {
              lshrDst = instField(ins, 16, 7);
              lshrShift = iv;
            }
          } else if (ins->row->enc == E_SOPC && !strcmp(nm, "s_cmp_lt_u32")) {
            unsigned s0 = instField(ins, 0, 8), s1 = instField(ins, 8, 8);
            uint32_t iv = 0;
            int ok = 0;
            if (s1 == metaW0S) {
              if (instSrcImm(ins, s0, &iv)) ok = 1;
              else if (s0 < R_SCC && brevOk[s0]) { iv = brevVal[s0]; ok = 1; }
            }
            if (ok && (iv & (iv + 1u)) == 0u && iv >= 0x00ffffffu && iv <= 0x7fffffffu) {
              maskKind = 0; maskVal = ((~iv) >> 24) & 0xffu;
            }
          }
        }
      }
      // H3: Track first `v_mul_i32_i24 v_c, s_a, s_b` (c_ * (c_ & 1)) and second `v_mul_i32_i24 v_c, imm, v_c`.
      // Reject if any v_mul_i32_i24 multiplying a VGPR has a non-immediate or out-of-range source!
      if ((ins->row->enc == E_VOP2 || ins->row->enc == E_VOP3) && !strcmp(nm, "v_mul_i32_i24")) {
        unsigned dst = (ins->row->enc == E_VOP2) ? instField(ins, 17, 8) : instField(ins, 0, 8);
        unsigned s0  = (ins->row->enc == E_VOP2) ? instField(ins, 0, 9)  : instField(ins, 32, 9);
        unsigned s1  = (ins->row->enc == E_VOP2) ? (256u + instField(ins, 9, 8)) : instField(ins, 41, 9);
        uint32_t iv = 0;
        if (s0 < R_SCC && s1 < R_SCC) {
          cullTmpV = dst; // first mul: c_ * (c_ & 1)
        } else if (s1 >= 256u && s1 < 512u && (s1 - 256u) == cullTmpV) {
          if (instSrcImm(ins, s0, &iv) && (iv == 0u || iv == 1u || iv == 0xffffffffu)) {
            rayCull = (iv == 1u) ? 1 : (iv == 0xffffffffu) ? -1 : 0;
            hasRayCull = 1;
          } else {
            free(inInner); free(outerOnly); return 0; // dynamic ray cull -> reject!
          }
        } else {
          free(inInner); free(outerOnly); return 0;
        }
      }
      if (ins->row->enc == E_VOP2 && !strcmp(nm, "v_or_b32")) {
        uint32_t iv = 0;
        if (instSrcImm(ins, instField(ins, 0, 9), &iv)) {
          if (iv == 4u) forceOpaque = 1;
          else if (iv == 8u) forceNonOpaque = 1;
        }
      }
      if (ins->row->enc == E_VOP3 && !strcmp(nm, "v_and_or_b32")) {
        uint32_t i1 = 0, i2 = 0;
        if (instSrcImm(ins, instField(ins, 41, 9), &i1) && i1 == 3u &&
            instSrcImm(ins, instField(ins, 50, 9), &i2)) {
          if (i2 == 4u) forceOpaque = 1;
          else if (i2 == 8u) forceNonOpaque = 1;
        }
      }
    }
  }
  if (maskKind < 0 || !hasRayCull) { free(inInner); free(outerOnly); return 0; }

  // 7. Extract BLAS candidate operands from innerHeader (M6: verify metaW0V derives from curNodeV + 0x30..0x3c, uniquely).
  unsigned resV = instField(blasInst, 40, 8);
  int curNodeV = mimgAddrVgpr(blasInst, 0);
  int blasTmaxV = mimgAddrVgpr(blasInst, 1);
  if (resV + 3u >= 256u || curNodeV < 0 || curNodeV >= 256 || blasTmaxV != tmaxV) {
    free(inInner); free(outerOnly); return 0;
  }
  unsigned ntypeV = 256u, metaW0V = 256u, triNodeV = 256u;
  int hasTriNode = 0, metaWords = 1, metaComp = 0, metaLoadCount = 0;
  {
    const Block *ib = &c->block[innerHeader];
    uint64_t nodeDerived[4] = {0};
    uint32_t nodeOff[256] = {0};
    for (uint32_t k = 0; k < ib->count; k++) {
      const Inst *ins = &c->op[ib->first + k].i;
      const char *nm = ins->row->name;
      if (ins->row->enc == E_VOP2 && !strcmp(nm, "v_and_b32") && instField(ins, 9, 8) == (unsigned)curNodeV) {
        uint32_t iv = 0;
        if (instSrcImm(ins, instField(ins, 0, 9), &iv) && iv == 7u)
          ntypeV = instField(ins, 17, 8);
      }
      if (ins->row->enc == E_VOP2 && !strcmp(nm, "v_lshrrev_b32") && instField(ins, 9, 8) == (unsigned)curNodeV) {
        uint32_t iv = 0;
        if (instSrcImm(ins, instField(ins, 0, 9), &iv) && iv == 3u) {
          unsigned d = instField(ins, 17, 8);
          vmaskPut(nodeDerived, d); nodeOff[d] = 0u;
        }
      }
      if (ins->row->enc == E_VOP3 && !strcmp(nm, "v_lshlrev_b64")) {
        uint32_t iv = 0;
        unsigned s1 = instField(ins, 41, 9);
        if (instSrcImm(ins, instField(ins, 32, 9), &iv) && iv == 6u && s1 >= 256u && s1 < 512u && vmaskHas(nodeDerived, s1 - 256u)) {
          unsigned d = instField(ins, 0, 8);
          vmaskPut(nodeDerived, d); nodeOff[d] = 0u;
        }
      }
      if (ins->row->enc == E_VOP3 && (!strcmp(nm, "v_add_co_u32") || !strcmp(nm, "v_add_nc_u32"))) {
        unsigned s0 = instField(ins, 32, 9), s1 = instField(ins, 41, 9), d = instField(ins, 0, 8);
        if ((s0 >= 256u && s0 < 512u && vmaskHas(nodeDerived, s0 - 256u)) ||
            (s1 >= 256u && s1 < 512u && vmaskHas(nodeDerived, s1 - 256u))) {
          vmaskPut(nodeDerived, d); nodeOff[d] = 0u;
        }
      }
      if (ins->row->enc == E_VOP2 && !strcmp(nm, "v_or_b32")) {
        unsigned v1 = instField(ins, 9, 8), d = instField(ins, 17, 8);
        uint32_t iv = 0;
        if (vmaskHas(nodeDerived, v1) && instSrcImm(ins, instField(ins, 0, 9), &iv)) {
          vmaskPut(nodeDerived, d); nodeOff[d] = nodeOff[v1] | iv;
        }
      }
      if (ins->row->enc == E_FLAT_GLBL && strstr(nm, "load")) {
        metaLoadCount++;
        if (strcmp(nm, "global_load_dword") != 0 && strcmp(nm, "global_load_dwordx4") != 0) {
          free(inInner); free(outerOnly); return 0;
        }
        unsigned va = instField(ins, 32, 8);
        uint32_t off = nodeOff[va] + instField(ins, 0, 12);
        if (!vmaskHas(nodeDerived, va) || off < 0x30u || off > 0x3cu || (off & 3u) != 0u) {
          free(inInner); free(outerOnly); return 0;
        }
        int mw = !strcmp(nm, "global_load_dwordx4") ? 4 : 1;
        if (mw == 4 && off != 0x30u) { free(inInner); free(outerOnly); return 0; }
        metaW0V = instField(ins, 56, 8);
        metaWords = mw;
        metaComp = (int)((off - 0x30u) >> 2);
      }
      if (ins->row->enc == E_VOP1 && !strcmp(nm, "v_mov_b32")) {
        unsigned s0 = instField(ins, 0, 9);
        unsigned dst = instField(ins, 17, 8);
        if (s0 == 256u + (unsigned)curNodeV && dst != (unsigned)curNodeV) {
          triNodeV = dst;
          hasTriNode = 1;
        }
      }
    }
  }
  if (metaLoadCount != 1 || ntypeV >= 256u || metaW0V + (unsigned)metaWords > 256u || !hasTriNode) {
    free(inInner); free(outerOnly); return 0;
  }

  // 8. Locate triCheckBlock (`v_cmpx_ne_u32 7, v_ntype`) and its immediate merge triMergeBlock inside inInner.
  int triCheckBlock = -1, triMergeBlock = -1;
  for (int u = 0; u < c->nblock; u++) {
    if (!inInner[u]) continue;
    const Block *bu = &c->block[u];
    for (uint32_t k = 0; k < bu->count; k++) {
      const Inst *ins = &c->op[bu->first + k].i;
      const char *nm = ins->row->name;
      if ((ins->row->enc == E_VOPC || ins->row->enc == E_VOP3) && strstr(nm, "cmpx") && strstr(nm, "ne_u32")) {
        unsigned s0 = (ins->row->enc == E_VOPC) ? instField(ins, 0, 9) : instField(ins, 32, 9);
        unsigned s1 = (ins->row->enc == E_VOPC) ? instField(ins, 9, 8) : instField(ins, 41, 9);
        unsigned v1 = (ins->row->enc == E_VOPC) ? s1 : (s1 >= 256u ? s1 - 256u : 256u);
        uint32_t iv = 0;
        if (v1 == ntypeV && instSrcImm(ins, s0, &iv) && iv == 7u) triCheckBlock = u;
      }
    }
  }
  if (triCheckBlock < 0) { free(inInner); free(outerOnly); return 0; }
  for (int e = 0; e < c->block[triCheckBlock].nnext; e++) {
    int nx = c->block[triCheckBlock].next[e];
    if (nx >= 0 && inInner[nx] && c->block[nx].merge && c->block[nx].idom == triCheckBlock) {
      triMergeBlock = nx;
    }
  }
  if (triMergeBlock < 0) { free(inInner); free(outerOnly); return 0; }

  // H1: Verify the triangle/callback region is single-exit into triMergeBlock (no block escapes region ∪ {triMergeBlock}).
  for (int u = 0; u < c->nblock; u++) {
    if (!inInner[u] || !doms(c, triCheckBlock, u) || doms(c, triMergeBlock, u)) continue;
    const Block *bu = &c->block[u];
    for (int e = 0; e < bu->nnext; e++) {
      int nx = bu->next[e];
      int ok = (nx == triMergeBlock) || (nx >= 0 && inInner[nx] && doms(c, triCheckBlock, nx) && !doms(c, triMergeBlock, nx));
      if (!ok) { free(inInner); free(outerOnly); return 0; }
    }
  }

  // 9. Inspect [triCheckBlock .. triMergeBlock): extract flags, tminV, acceptFirstHit/stateV (M5), and SGPR/VGPR uses (M1).
  unsigned flagsV = 256u, flagsS = R_COUNT, tminV = 256u, stateV = 256u;
  int hasFlags = 0, flagsIsSgpr = 0, hasTminV = 0, acceptFirstHit = 0, stateCndCount = 0;
  int bfeBlock = -1;
  Regs triUseS = {{0}};
  uint64_t triUseV[4] = {0}, triDefV[4] = {0};
  for (int oi = 0; oi < c->norder; oi++) {
    int u = c->order[oi];
    if (!inInner[u] || !doms(c, triCheckBlock, u) || doms(c, triMergeBlock, u)) continue;
    const Block *bu = &c->block[u];
    for (uint32_t k = 0; k < bu->count; k++) {
      const Op *op = &c->op[bu->first + k];
      const Inst *ins = &op->i;
      const char *nm = ins->row->name;
      for (int w = 0; w < 3; w++) triUseS.w[w] |= op->use.w[w];
      uint64_t tu[4] = {0}, td[4] = {0};
      if (!opVgprUseDef(ins, tu, td)) { free(inInner); free(outerOnly); return 0; }
      for (int w = 0; w < 4; w++) {
        triUseV[w] |= tu[w] & ~triDefV[w];
        triDefV[w] |= td[w];
      }
      if (!hasFlags && ins->row->enc == E_VOP3 && !strcmp(nm, "v_bfe_i32")) {
        uint32_t i1 = 0, i2 = 0;
        if (instSrcImm(ins, instField(ins, 41, 9), &i1) && i1 == 2u &&
            instSrcImm(ins, instField(ins, 50, 9), &i2) && i2 == 2u) {
          unsigned s0 = instField(ins, 32, 9);
          if (s0 >= 256u && s0 < 512u) { flagsV = s0 - 256u; hasFlags = 1; flagsIsSgpr = 0; bfeBlock = u; }
          else if (s0 < R_SCC) { flagsS = s0; hasFlags = 1; flagsIsSgpr = 1; bfeBlock = u; }
        }
      }
      if (ins->row->enc == E_VOP3 && !strcmp(nm, "v_cndmask_b32")) {
        uint32_t i0 = 0, i1 = 0;
        if (instSrcImm(ins, instField(ins, 32, 9), &i0) && i0 == 3u &&
            instSrcImm(ins, instField(ins, 41, 9), &i1) && i1 == 0u) {
          acceptFirstHit = 1;
          stateV = instField(ins, 0, 8);
          stateCndCount++;
        }
      }
    }
  }
  if (!hasFlags || bfeBlock < 0 || stateCndCount > 1) { free(inInner); free(outerOnly); return 0; }

  // M5: Verify stateV matches the inner loop's termination compare (`v_cmp_ne/eq_u32 3, stateV` or via timeout select).
  {
    int termHasState3 = 0, termReadsStateV = 0;
    for (int u = 0; u < c->nblock; u++) {
      if (!inInner[u] || (doms(c, triCheckBlock, u) && !doms(c, triMergeBlock, u))) continue;
      const Block *bu = &c->block[u];
      unsigned stateAliasV = acceptFirstHit ? stateV : 256u;
      for (uint32_t k = 0; k < bu->count; k++) {
        const Inst *ins = &c->op[bu->first + k].i;
        const char *nm = ins->row->name;
        if (acceptFirstHit && (ins->row->enc == E_VOP2 || ins->row->enc == E_VOP3) && !strcmp(nm, "v_cndmask_b32")) {
          uint32_t i0 = 0;
          unsigned s0 = (ins->row->enc == E_VOP2) ? instField(ins, 0, 9) : instField(ins, 32, 9);
          unsigned v1 = (ins->row->enc == E_VOP2) ? instField(ins, 9, 8)
                        : (instField(ins, 41, 9) >= 256u ? instField(ins, 41, 9) - 256u : 256u);
          unsigned dst = (ins->row->enc == E_VOP2) ? instField(ins, 17, 8) : instField(ins, 0, 8);
          if (instSrcImm(ins, s0, &i0) && i0 == 0u && v1 == stateV) stateAliasV = dst;
        }
        if ((ins->row->enc == E_VOPC || ins->row->enc == E_VOP3) && strstr(nm, "cmp") &&
            (strstr(nm, "ne_u32") || strstr(nm, "eq_u32"))) {
          unsigned s0 = (ins->row->enc == E_VOPC) ? instField(ins, 0, 9) : instField(ins, 32, 9);
          unsigned s1 = (ins->row->enc == E_VOPC) ? instField(ins, 9, 8) : instField(ins, 41, 9);
          unsigned v1 = (ins->row->enc == E_VOPC) ? s1 : (s1 >= 256u ? s1 - 256u : 256u);
          uint32_t iv = 0;
          if (instSrcImm(ins, s0, &iv) && iv == 3u && v1 < 256u) {
            termHasState3 = 1;
            if (acceptFirstHit && (v1 == stateV || v1 == stateAliasV)) termReadsStateV = 1;
          }
        }
      }
    }
    if (acceptFirstHit && !termReadsStateV) { free(inInner); free(outerOnly); return 0; }
    if (!acceptFirstHit && termHasState3) { free(inInner); free(outerOnly); return 0; }
  }

  // M10: Verify region only reads flagsS/flagsV via the matched `v_bfe_i32 _, f, 2, 2` and opacity `v_bfe_u32 _, f, 4, 2`.
  {
    unsigned fc = flagsIsSgpr ? flagsS : (256u + flagsV);
    for (int u = 0; u < c->nblock; u++) {
      if (!inInner[u] || !doms(c, triCheckBlock, u) || doms(c, triMergeBlock, u)) continue;
      const Block *bu = &c->block[u];
      for (uint32_t k = 0; k < bu->count; k++) {
        const Op *op = &c->op[bu->first + k];
        const Inst *ins = &op->i;
        const char *nm = ins->row->name;
        int usesF = 0;
        if (flagsIsSgpr) {
          usesF = regHas(&op->use, flagsS);
        } else {
          uint64_t tu[4] = {0}, td[4] = {0};
          opVgprUseDef(ins, tu, td);
          usesF = vmaskHas(tu, flagsV);
        }
        if (!usesF) continue;
        uint32_t i1 = 0, i2 = 0;
        int ok = 0;
        if (ins->row->enc == E_VOP3 && !strcmp(nm, "v_bfe_i32") && instField(ins, 32, 9) == fc &&
            instSrcImm(ins, instField(ins, 41, 9), &i1) && i1 == 2u &&
            instSrcImm(ins, instField(ins, 50, 9), &i2) && i2 == 2u) ok = 1;
        if (ins->row->enc == E_VOP3 && !strcmp(nm, "v_bfe_u32") && instField(ins, 32, 9) == fc &&
            instSrcImm(ins, instField(ins, 41, 9), &i1) && i1 == 4u &&
            instSrcImm(ins, instField(ins, 50, 9), &i2) && i2 == 2u) ok = 1;
        if (!ok) { free(inInner); free(outerOnly); return 0; }
      }
    }
  }

  // Extract optional non-zero tminV from the same block as v_bfe_i32(_, 2, 2): `v_cmp_ge_f32 v_t, v_tmin`.
  {
    const Block *bf = &c->block[bfeBlock];
    for (uint32_t k = 0; k < bf->count; k++) {
      const Inst *ins = &c->op[bf->first + k].i;
      const char *nm = ins->row->name;
      if ((ins->row->enc == E_VOPC || ins->row->enc == E_VOP3) && strstr(nm, "cmp") && strstr(nm, "ge_f32")) {
        unsigned s0 = (ins->row->enc == E_VOPC) ? instField(ins, 0, 9) : instField(ins, 32, 9);
        unsigned s1 = (ins->row->enc == E_VOPC) ? instField(ins, 9, 8) : instField(ins, 41, 9);
        unsigned v1 = (ins->row->enc == E_VOPC) ? s1 : (s1 >= 256u ? s1 - 256u : 256u);
        if (s0 >= 256u && s0 < 512u && v1 < 256u) { tminV = v1; hasTminV = 1; break; }
      }
    }
  }

  int needInstNodeS = regHas(&triUseS, instNodeS) && regHas(&c->block[triCheckBlock].in, instNodeS);
  int needInstOffS = (instOffLoS + 1u < R_SCC) &&
                     ((regHas(&triUseS, instOffLoS) && regHas(&c->block[triCheckBlock].in, instOffLoS)) ||
                      (regHas(&triUseS, instOffHiS) && regHas(&c->block[triCheckBlock].in, instOffHiS)));
  if (needInstNodeS && c->block[triCheckBlock].kind[instNodeS] == KIND_M) { free(inInner); free(outerOnly); return 0; }
  if (needInstOffS && (c->block[triCheckBlock].kind[instOffLoS] == KIND_M || c->block[triCheckBlock].kind[instOffHiS] == KIND_M)) {
    free(inInner); free(outerOnly); return 0;
  }
  if (flagsIsSgpr && c->block[triCheckBlock].kind[flagsS] == KIND_M) { free(inInner); free(outerOnly); return 0; }

  // M3: For every SGPR in triUseS ∩ triCheckBlock.in (other than R_EXEC and rebuilt SGPRs), require kind[r]
  // to match across header, innerHeader, triCheckBlock, and triMergeBlock, or be KIND_BOTH at header.
  for (unsigned r = 0; r < R_SCC; r++) {
    if (r == R_EXEC || r == R_EXEC + 1) continue;
    if (needInstNodeS && r == instNodeS) continue;
    if (needInstOffS && (r == instOffLoS || r == instOffHiS)) continue;
    if (flagsIsSgpr && r == flagsS) continue;
    if (!regHas(&triUseS, r) || !regHas(&c->block[triCheckBlock].in, r)) continue;
    uint8_t kh = c->block[header].kind[r];
    if (kh == KIND_BOTH) continue;
    if (kh != c->block[triCheckBlock].kind[r]) { free(inInner); free(outerOnly); return 0; }
    if (regHas(&c->block[innerHeader].in, r) && kh != c->block[innerHeader].kind[r]) {
      free(inInner); free(outerOnly); return 0;
    }
    if (regHas(&c->block[triMergeBlock].in, r) && kh != c->block[triMergeBlock].kind[r]) {
      free(inInner); free(outerOnly); return 0;
    }
  }

  // M1 + M2 + L4: Soundness check on ALL skipped Phase 1/2 defs vs:
  //   (a) SGPRs (including R_SCC) live-in & used in [triCheckBlock .. triMergeBlock)
  //   (b) VGPRs upward-exposed in [triCheckBlock .. triMergeBlock)
  //   (c) VGPRs upward-exposed live at postMerge (M2)
  {
    Regs p12DefS = {{0}};
    uint64_t p12DefV[4] = {0}, rebuiltV[4] = {0}, postLiveV[4] = {0};
    for (unsigned k = 0; k < 4u; k++) vmaskPut(rebuiltV, resV + k);
    vmaskPut(rebuiltV, ntypeV);
    vmaskPut(rebuiltV, (unsigned)curNodeV);
    vmaskPut(rebuiltV, triNodeV);
    for (int k = 0; k < metaWords; k++) vmaskPut(rebuiltV, metaW0V + (unsigned)k);
    if (!flagsIsSgpr) vmaskPut(rebuiltV, flagsV);
    if (acceptFirstHit) vmaskPut(rebuiltV, stateV);

    for (int u = 0; u < c->nblock; u++) {
      if (!inOuter[u]) continue;
      if (inInner[u] && doms(c, triCheckBlock, u) && !doms(c, triMergeBlock, u)) continue;
      for (uint32_t k = 0; k < c->block[u].count; k++) {
        for (int w = 0; w < 3; w++) p12DefS.w[w] |= c->op[c->block[u].first + k].def.w[w];
        uint64_t tu[4] = {0}, td[4] = {0};
        if (!opVgprUseDef(&c->op[c->block[u].first + k].i, tu, td)) {
          free(inInner); free(outerOnly); return 0;
        }
        for (int w = 0; w < 4; w++) p12DefV[w] |= td[w];
      }
    }
    for (unsigned r = 0; r <= R_SCC; r++) {
      if (r == R_EXEC || r == R_EXEC + 1) continue;
      if (needInstNodeS && r == instNodeS) continue;
      if (needInstOffS && (r == instOffLoS || r == instOffHiS)) continue;
      if (flagsIsSgpr && r == flagsS) continue;
      if (regHas(&triUseS, r) && regHas(&p12DefS, r) && regHas(&c->block[triCheckBlock].in, r)) {
        free(inInner); free(outerOnly); return 0;
      }
    }
    for (int w = 0; w < 4; w++) {
      if (triUseV[w] & p12DefV[w] & ~rebuiltV[w]) {
        free(inInner); free(outerOnly); return 0;
      }
    }
    // M2: Check upward-exposed VGPR uses reachable from postMerge against skipped-block VGPR defs.
    if (!computeVgprLiveInAt(c, postMerge, postLiveV)) {
      free(inInner); free(outerOnly); return 0;
    }
    uint64_t allowedPostSkipV[4] = {0};
    if (hasTimeout) vmaskPut(allowedPostSkipV, timeoutV);
    for (int w = 0; w < 4; w++) {
      if (postLiveV[w] & p12DefV[w] & ~allowedPostSkipV[w]) {
        free(inInner); free(outerOnly); return 0;
      }
    }
  }

  // 10. Compute phase12Blocks and forward steering paths: header -> innerHeader and innerHeader -> triCheckBlock.
  uint8_t *p12 = calloc((size_t)c->nblock, 1);
  uint8_t *steer = calloc((size_t)c->nblock, 1);
  if (!p12 || !steer) { free(p12); free(steer); free(inInner); free(outerOnly); return 0; }
  for (int u = 0; u < c->nblock; u++) {
    if (!inOuter[u]) continue;
    if (inInner[u] && doms(c, triCheckBlock, u) && !doms(c, triMergeBlock, u)) continue;
    p12[u] = 1;
  }
  if (!findSteerPath(c, header, innerHeader, outerOnly, steer) ||
      !findSteerPath(c, innerHeader, triCheckBlock, inInner, steer)) {
    free(p12); free(steer); free(inInner); free(outerOnly); return 0;
  }

  free(inInner);
  free(outerOnly);

  out->id = ++c->label;
  out->is32 = 1;
  out->header = header;
  out->innerHeader = innerHeader;
  out->postMerge = postMerge;
  out->phase2Block = -1;
  out->bvhBlock = tlasBlock;
  out->instBlock = -1;
  out->triCheckBlock = triCheckBlock;
  out->triMergeBlock = triMergeBlock;
  out->backBlock = -1;
  out->phase12Blocks = p12;
  out->steer = steer;
  out->tlasBaseS = tlasBaseS;
  out->activeMaskS = activeMaskS;
  out->instNodeS = instNodeS;
  out->instOffLoS = instOffLoS;
  out->instOffHiS = instOffHiS;
  out->flagsS = flagsS;
  for (int k = 0; k < 3; k++) {
    out->origV[k] = origR[k]; out->origIsSgpr[k] = origS[k];
    out->dirV[k]  = dirR[k];  out->dirIsSgpr[k]  = dirS[k];
  }
  out->tmaxV = (unsigned)tmaxV;
  out->tminV = tminV;
  out->resV = resV;
  out->ntypeV = ntypeV;
  out->curNodeV = (unsigned)curNodeV;
  out->triNodeV = triNodeV;
  out->metaW0V = metaW0V;
  out->metaWords = metaWords;
  out->metaComp = metaComp;
  out->flagsV = flagsV;
  out->stateV = stateV;
  out->timeoutV = timeoutV;
  out->hasTriNode = hasTriNode;
  out->hasFlags = hasFlags;
  out->hasTimeout = hasTimeout;
  out->hasTminV = hasTminV;
  out->flagsIsSgpr = flagsIsSgpr;
  out->hasRayCull = hasRayCull;
  out->needInstNodeS = needInstNodeS;
  out->needInstOffS = needInstOffS;
  out->needWaterfall = (needInstNodeS || needInstOffS || flagsIsSgpr) ? 1 : 0;
  if (c->rtNative && out->needWaterfall) {
    Regs own = {{0}};
    if (needInstNodeS) regPut(&own, instNodeS);
    if (needInstOffS) { regPut(&own, instOffLoS); regPut(&own, instOffHiS); }
    if (flagsIsSgpr) regPut(&own, flagsS);
    out->laneWise = rtLaneTest(c, triCheckBlock, triMergeBlock, &own);
  }
  out->forceOpaque = forceOpaque;
  out->forceNonOpaque = forceNonOpaque;
  out->acceptFirstHit = acceptFirstHit;
  out->oneByOne = c->rtNative && ((c->p->forms & SHADER_FORM_RT_ALL) || (acceptFirstHit && ((c->p->forms & SHADER_FORM_RT_ONE_BY_ONE) || rtReadsPicture(c, NULL, triCheckBlock, triMergeBlock))));
  out->rayCull = rayCull;
  out->maskKind = maskKind;
  out->maskVal = maskVal;
  out->seq = (int)c->usesHwRt++;
  rtNoteLoop(c, header, out->seq);
  c->usesBvh = 1;
  c->usesMemory = 1;
  c->anyMask = 1;
  c->crossLane = 1;
  return 1;
}

int rtAnalyzeLoop(C *c, int header, const uint8_t *inLoop, RtLoop *out) {
  memset(out, 0, sizeof *out);
  if (c->disableHwRt) return 0;
  if (!inLoop || c->whole || !c->reducible || c->p->stage != GPU_COMPUTE || c->dual ||
      ((c->wave64 || c->tg64) && !(c->tg64 && c->rtNative))) return 0;   // 64 lanes: only as one thread per lane

  int n64 = 0, n32 = 0;
  for (int u = 0; u < c->nblock; u++) {
    if (!inLoop[u]) continue;
    const Block *bu = &c->block[u];
    for (uint32_t k = 0; k < bu->count; k++) {
      const Inst *ins = &c->op[bu->first + k].i;
      if (ins->row->enc == E_MIMG && !strncmp(ins->row->name, "image_bvh", 9)) {
        if (!strcmp(ins->row->name, "image_bvh64_intersect_ray")) n64++;
        else if (!strcmp(ins->row->name, "image_bvh_intersect_ray")) n32++;
        else return 0;
      }
    }
  }
  if (n64 == 1 && n32 == 0) return rtAnalyzeLoop64(c, header, inLoop, out);
  if (n32 == 2 && n64 == 0) return rtAnalyzeLoop32(c, header, inLoop, out);
  return 0;
}

// The block of the instruction being written.
int rtBlockNow(const C *c) {
  const uint32_t at = (uint32_t)(c->now - c->op);
  for (int b = 0; b < c->nblock; b++) if (at >= c->block[b].first && at < c->block[b].first + c->block[b].count) return b;
  return -1;
}

// --- Hit forwarding: a read of one of the hit's own words, told by how its address is made.
// g_rt_words answers every read by looking through all the hits it can meet. Most reads of a hit's nodes say themselves what they want: `0x34 | node` is word 0x34 of a node, a node under
// a base shifted up by 8 is a triangle's, any other an instance's, and the hit is the one the last loop before the read has taken. That is a GUESS: it chooses which hit and which word
// g_rt_hit compares with first. Whether the address is that word is decided when the shader runs, on the address itself, and everything else goes the old way. So a wrong guess costs one
// comparison and can't change a value.
typedef struct { const Op *op; int b; } RtDef;
// The last instruction before op `at` that writes VGPR v: in its block, then up the dominators. What lies on side paths between isn't looked at: a guess needs no more.
static RtDef rtLastDef(const C *c, int b, uint32_t at, unsigned v) {
  for (int steps = 0; b >= 0 && steps < 24; steps++, b = b ? c->block[b].idom : -1) {
    const Block *k = &c->block[b];
    uint32_t end = k->first + k->count;
    if (at >= k->first && at < end) end = at;
    while (end-- > k->first) {
      uint64_t use[4] = {0}, def[4] = {0};
      if (!opVgprUseDef(&c->op[end].i, use, def)) return (RtDef){0};
      if (def[v >> 6] >> (v & 63u) & 1u) return (RtDef){&c->op[end], b};
    }
    at = ~0u;
  }
  return (RtDef){0};
}
static uint32_t rtOpAt(const C *c, const Op *o) { return (uint32_t)(o - c->op); }
// Whether v is a scalar or a constant moved into the lanes: an instance node's base, kept >> 8 by some shaders too, comes that way; a triangle's is read from its instance.
static int rtFromScalar(const C *c, int b, uint32_t at, unsigned v) {
  for (int steps = 0; steps < 8; steps++) {
    RtDef d = rtLastDef(c, b, at, v);
    if (!d.op || d.op->i.form != FORM_PLAIN || strcmp(d.op->i.row->name, "v_mov_b32") || d.op->i.row->enc != E_VOP1) return 0;
    const unsigned x = instField(&d.op->i, 0, 9);
    if (x < 256u) return 1;
    v = x - 256u; b = d.b; at = rtOpAt(c, d.op);
  }
  return 0;
}
// Whether v's value comes from a base shifted up by 8, as a triangle's node does (its structure's address is kept >> 8).
static int rtFromBlas(const C *c, int b, uint32_t at, unsigned v, int depth, int *budget) {
  if (depth > 6 || --*budget < 0) return 0;
  RtDef d = rtLastDef(c, b, at, v);
  if (!d.op) return 0;
  const Inst *i = &d.op->i;
  uint32_t k;
  if (!strcmp(i->row->name, "v_lshlrev_b64")) return i->row->enc == E_VOP3 && instSrcImm(i, instField(i, 32, 9), &k) && k == 8u &&
    !(instField(i, 41, 9) >= 256u && rtFromScalar(c, d.b, rtOpAt(c, d.op), instField(i, 41, 9) - 256u));
  if (i->row->enc != E_VOP1 && i->row->enc != E_VOP2 && i->row->enc != E_VOP3) return 0;
  uint64_t use[4] = {0}, def[4] = {0};
  if (!opVgprUseDef(i, use, def)) return 0;
  for (unsigned r = 0; r < 256u; r++) if ((use[r >> 6] >> (r & 63u) & 1u) && rtFromBlas(c, d.b, rtOpAt(c, d.op), r, depth + 1, budget)) return 1;
  return 0;
}
// What a scalar adds to an address in its low byte, as far as its last writer says: `s_or_b32 s, base, 0x70`, bases are whole 256 bytes. 0: it doesn't say, or nothing.
static uint32_t rtLowByte(const C *c, int b, uint32_t at, unsigned s) {
  for (int steps = 0; b >= 0 && steps < 24; steps++, b = b ? c->block[b].idom : -1) {
    const Block *k = &c->block[b];
    uint32_t end = k->first + k->count;
    if (at >= k->first && at < end) end = at;
    while (end-- > k->first) {
      if (!regHas(&c->op[end].def, s)) continue;
      const Inst *i = &c->op[end].i;
      uint32_t v;
      if (i->row->enc != E_SOP2 || (strcmp(i->row->name, "s_or_b32") && strcmp(i->row->name, "s_add_u32"))) return 0u;
      return (instSrcImm(i, instField(i, 0, 8), &v) || instSrcImm(i, instField(i, 8, 8), &v)) && v < 0x100u ? v : 0u;
    }
    at = ~0u;
  }
  return 0u;
}
enum { RT_ANY_WORD = 16 };   // a triangle's word 12 to 15, which one is worked out when the shader runs
// The word of its node a read asks for: 12 to 15 and 28 (instance), 12 to 15 and RT_ANY_WORD (triangle). 0 and the reason when the address doesn't say.
int rtHitGuess(const C *c, unsigned lo, unsigned sa, int off, unsigned words, int *tri, int *why) {
  int b = rtBlockNow(c);
  uint32_t at = (uint32_t)(c->now - c->op), sum = (uint32_t)off;
  const int b0 = b; const unsigned lo0 = lo;
  if (sa != R_NULL) { *why = RT_HIT_BASE; return 0; }
  for (int steps = 0; steps < 8; steps++) {
    RtDef d = rtLastDef(c, b, at, lo);
    if (!d.op) break;
    const Inst *i = &d.op->i;
    const char *n = i->row->name;
    const int e = i->row->enc;
    if (i->form != FORM_PLAIN || (e != E_VOP1 && e != E_VOP2 && e != E_VOP3)) break;
    const unsigned x = instField(i, e == E_VOP3 ? 32 : 0, 9), y = e == E_VOP1 ? 0u : e == E_VOP3 ? instField(i, 41, 9) : 256u + instField(i, 9, 8);
    uint32_t k;
    unsigned from;
    if (!strcmp(n, "v_mov_b32")) { if (x < 256u) { *why = RT_HIT_BASE; return 0; } from = x; }   // the same address for all lanes: a structure's head, not a hit's node
    else if (!strcmp(n, "v_or_b32") || !strcmp(n, "v_add_nc_u32") || !strcmp(n, "v_add_co_u32")) {
      if (instSrcImm(i, x, &k) && y >= 256u) from = y; else if (instSrcImm(i, y, &k) && x >= 256u) from = x;
      else if (x < R_SCC && y >= 256u) { k = rtLowByte(c, d.b, rtOpAt(c, d.op), x); if (!k) break; from = y; }   // a scalar base with the word in it, and the lane's node
      else if (y < R_SCC && x >= 256u) { k = rtLowByte(c, d.b, rtOpAt(c, d.op), y); if (!k) break; from = x; }
      else if (x >= 256u && y >= 256u && words == 1u) {   // a base and an offset, both the lane's own: `0x70 | offset` is the instance's number
        for (int q = 0; q < 2; q++) {
          RtDef o = rtLastDef(c, d.b, rtOpAt(c, d.op), (q ? y : x) - 256u);
          if (!o.op || o.op->i.form != FORM_PLAIN || strcmp(o.op->i.row->name, "v_or_b32") || (o.op->i.row->enc != E_VOP2 && o.op->i.row->enc != E_VOP3)) continue;
          const int v3 = o.op->i.row->enc == E_VOP3;
          if ((instSrcImm(&o.op->i, instField(&o.op->i, v3 ? 32 : 0, 9), &k) || (v3 && instSrcImm(&o.op->i, instField(&o.op->i, 41, 9), &k))) && sum + k == 0x70u) { *tri = 0; return 28; }
        }
        break;
      } else break;
      sum += k;
    } else break;
    lo = from - 256u; b = d.b; at = rtOpAt(c, d.op);
  }
  const int inst = sum == 0x70u && words == 1u;
  if (!inst && !((sum & 3u) == 0u && sum >= 0x30u && sum + 4u * words <= 0x40u)) {
    int budget = 64;
    if (words == 1u && !(off & 3) && rtFromBlas(c, b0, (uint32_t)(c->now - c->op), lo0, 0, &budget)) { *tri = 1; return RT_ANY_WORD; }
    *why = RT_HIT_WORD; return 0;
  }
  int budget = 64;
  *tri = !inst && rtFromBlas(c, b, at, lo, 0, &budget);
  return (int)(sum >> 2);
}
// The entry of the last loop before the instruction being written, or -1 when that loop can't be told or is still running: then only the candidate, entry 0, is compared.
static int rtLastLoop(const C *c) {
  if (rtInLoop(c)) return -1;
  int best = -1;
  const int b = rtBlockNow(c);
  for (int l = 0; l < (int)c->usesHwRt && l < RT_LOOPS; l++) if (doms(c, c->rtHead[l], b) && (best < 0 || doms(c, c->rtHead[best], c->rtHead[l]))) best = l;
  return best;
}
// The question to the hit for the read being written, or NULL: `g_rt_hit(...)`, true when it has put the words into n_.
const char *rtHitTry(C *c, unsigned lo, unsigned sa, int off, unsigned words, const char *gva) {
  if (c->pass != PASS_TEXT) return NULL;
  int tri = 0, why = 0;
  const int k = c->usesHwRt ? rtHitGuess(c, lo, sa, off, words, &tri, &why) : (why = RT_HIT_EARLY, 0);
  if (!k) { c->rtHits.kept[why]++; return NULL; }
  const int l = rtLastLoop(c);
  c->rtHits.taken[tri]++;
  const char *keep = l < 0 ? "0u" : tmp(c, "RT_KEEPS_%d_", l);
  return tmp(c, "g_rt_hit(%s, rt_seen_, %s, RT_SEES_%d_, %s, %du, %uu, n_)", gva, keep, rtBlockNow(c), tri ? "true" : "false", k, words);
}

#define RT_QUERY "metal::raytracing::intersection_query<metal::raytracing::triangle_data, metal::raytracing::instancing> "
// The table of hits a shader can read back (rt_seen_), written when all of its loops are known: entry 0 is the candidate
// of the loop that runs, every other one a hit that was taken. Two loops share an entry when neither can run after the
// other; RT_KEEPS_<loop> is a loop's entry. RT_SEES_<block> says which entries a read in that block can meet: those of
// the loops that can have run before it. A read no loop comes before looks nothing up.
void rtEmitSeen(C *c, Text *t) {
  if (c->rtWords) { textAdd(t, "%s", __builtin_popcount(c->onlyHits) == (int)c->usesHwRt ? "" : RT_QUERY "rt_iq_;\nRtWalk rt_w_; RtCand rt_c_;\n"); rtHitDeclare(c, t); return; }
  const int n = (int)c->usesHwRt, nb = c->nblock;
  int slot[RT_LOOPS], slots = 0;
  uint8_t *reach = calloc((size_t)n * (size_t)nb + 1, 1);
  int *stack = malloc(((size_t)nb + 1) * sizeof(int));
  if (!reach || !stack) { free(reach); free(stack); refuse(c, "oom in rtEmitSeen"); }
  for (int l = 0; l < n; l++) {
    uint8_t *r = reach + (size_t)l * (size_t)nb;
    int sp = 0;
    r[c->rtHead[l]] = 1; stack[sp++] = c->rtHead[l];
    while (sp) {
      const Block *b = &c->block[stack[--sp]];
      for (int k = 0; k < b->nnext; k++) if (b->next[k] >= 0 && !r[b->next[k]]) { r[b->next[k]] = 1; stack[sp++] = b->next[k]; }
    }
  }
  for (int l = 0; l < n; l++) {
    for (slot[l] = 0; ; slot[l]++) {
      int taken = 0;
      for (int o = 0; o < l; o++) if (slot[o] == slot[l] && (reach[(size_t)o * nb + c->rtHead[l]] || reach[(size_t)l * nb + c->rtHead[o]])) taken = 1;
      if (!taken) break;
    }
    if (slot[l] >= slots) slots = slot[l] + 1;
    textAdd(t, "#define RT_KEEPS_%d_ %d\n", l, 1 + slot[l]);
  }
  for (int b = -1; b < nb; b++) {
    uint32_t sees = 0;
    for (int l = 0; l < n; l++) if (!(c->onlyHits >> l & 1u) && (b < 0 || reach[(size_t)l * nb + b])) sees |= 1u | 2u << slot[l];
    if (b < 0) textAdd(t, "#define RT_SEES_ALL_ 0x%xu\n", sees);
    else textAdd(t, "#define RT_SEES_%d_ 0x%xu\n", b, sees);
  }
  if (__builtin_popcount(c->onlyHits) == n) textAdd(t, "RtSeen rt_seen_[1] = {};\n");
  else textAdd(t, "RtSeen rt_seen_[%d] = {};\n" RT_QUERY "rt_iq_;\nRtWalk rt_w_; RtCand rt_c_;\n", 1 + slots);
  free(reach); free(stack);
}

// Whether the instruction being written belongs to the lowered loop. Text of blocks after a loop can stand inside its braces.
int rtInLoop(const C *c) {
  const RtLoop *rt = (const RtLoop *)c->rtLoop;
  if (!rt || !rt->body) return 0;
  const uint32_t at = (uint32_t)(c->now - c->op);
  for (int b = 0; b < c->nblock; b++) if (rt->body[b] && at >= c->block[b].first && at < c->block[b].first + c->block[b].count) return 1;
  return 0;
}

void rtFreeLoop(RtLoop *rt) {
  free(rt->phase12Blocks);
  rt->phase12Blocks = NULL;
  free(rt->steer);
  rt->steer = NULL;
}

// M11: Mark all VGPRs, SGPRs, and mask registers directly emitted by rt.c.
static void rtMarkV(C *c, unsigned v) {
  if (v < 256u) c->usesV[v] = 1;
}
static void rtMarkS(C *c, unsigned s) {
  if (s < R_SCC) markS(c, s);
}
static void rtMarkM(C *c, unsigned m) {
  if (m < R_SCC) markM(c, m);
}

// The number of a mask the loop's top sets. With 64 lanes that is a barrier each time round, so only where the block it enters reads it.
static void rtMaskNumber(C *c, unsigned m, int block) {
  if (block >= 0 && c->block[block].kind[m] == KIND_M) return;
  rtMarkS(c, m + 1u);
  textAdd(&c->body, "  { uint2 b_ = BALLOT64(m%u); s%u = b_.x; s%u = b_.y; }\n", m, m, m + 1u);
}

// Is there a Metal scene to trace? Against the Metal scene alone (rtNative) the answer is always yes, as a constant: the
// walk over the console's own tree, which nothing builds there, then drops out of the program, with the registers it held.
// A structure we don't have gives no hit (rt_ok_).
static const char *rtHwText(C *c, int id) {
  return c->rtNative ? tmp(c, "constexpr bool rt_hw_%d_ = true;\nconst bool rt_ok_%d_ = (rt_tlas_%d_ != nullptr);\n", id, id, id)
                     : tmp(c, "const bool rt_hw_%d_ = (rt_tlas_%d_ != nullptr);\n", id, id);
}
// One query object for all of a shader's loops: each object has a room of its own in the ray unit's scratch memory, and a
// wave is never in two loops at once (Apple, "Learn performance best practices for Metal shaders", 23:39: reuse by reset).
static const char *rtQuery(C *c, int id) {
  return c->rtNative ? tmp(c, "thread " RT_QUERY "&rt_iq_%d_ = rt_iq_;\n", id) : tmp(c, RT_QUERY "rt_iq_%d_;\n", id);
}
// Native: rt_w_ holds the ray and how far it has come, rt_c_ the triangle the program looks at (g_rt_next, rtEmitHelpers).
// A hit test that reads a picture (a leaf's holes) refuses triangles often. Of a ray that is over with the first triangle taken, the program then gets them one by one from the start:
// asking for any triangle first, as if all were solid, is a walk of its own that a refusal makes worthless. Only a matter of speed: the console hands triangles out in no particular order.
static int rtReadsPicture(const C *c, const uint8_t *in, int from, int merge) {
  for (int u = 0; u < c->nblock; u++) {
    if ((in && !in[u]) || !doms(c, from, u) || doms(c, merge, u)) continue;
    for (uint32_t k = 0; k < c->block[u].count; k++) {
      const Inst *i = &c->op[c->block[u].first + k].i;
      if (i->row->enc == E_MIMG && strncmp(i->row->name, "image_bvh", 9)) return 1;
    }
  }
  return 0;
}
static const char *rtStart(C *c, int id) { return c->rtNative ? "g_rt_start(rt_w_, " : tmp(c, "g_rt_init_query(rt_iq_%d_, ", id); }
static const char *rtNext(C *c, const RtLoop *rt) {
  return c->rtNative ? tmp(c, "g_rt_next(rt_w_, rt_iq_, rt_c_, %s, %s)", rt->acceptFirstHit ? "true" : "false", rt->oneByOne ? "true" : "false") : tmp(c, "rt_iq_%d_.next()", rt->id);
}
static const char *rtCand(C *c, int id) { return c->rtNative ? "rt_c_" : tmp(c, "rt_iq_%d_", id); }
static const char *rtCommit(C *c, int id) { return c->rtNative ? "g_rt_commit(rt_w_, rt_iq_)" : tmp(c, "rt_iq_%d_.commit_triangle_intersection()", id); }
static const char *rtAbort(C *c, int id) { return c->rtNative ? "rt_w_.st = 3u" : tmp(c, "rt_iq_%d_.abort()", id); }
static const char *rtOk(C *c, int id) { return c->rtNative ? tmp(c, " && rt_ok_%d_", id) : ""; }

void rtEmitPreLoop(C *c, const RtLoop *rt) {
  int id = rt->id;
  if (c->rtWords && !(c->rtPlanned[rt->header >> 6 & 63] >> (rt->header & 63) & 1u)) refuse(c, "rt-native: a ray loop rtPlanWords did not see");
  // M4: Ensure m126/s126 are synchronized before reading m126.
  needKind(c, R_EXEC, KIND_BOTH);
  rtMarkM(c, R_EXEC);
  rtMarkS(c, R_EXEC);
  for (int k = 0; k < 3; k++) {
    if (rt->origIsSgpr[k]) rtMarkS(c, rt->origV[k]); else rtMarkV(c, rt->origV[k]);
    if (rt->dirIsSgpr[k])  rtMarkS(c, rt->dirV[k]);  else rtMarkV(c, rt->dirV[k]);
  }
  rtMarkV(c, rt->tmaxV);
  if (rt->hasTminV) rtMarkV(c, rt->tminV);
  if (rt->hasTimeout) rtMarkV(c, rt->timeoutV);
  if (rt->hasIter) rtMarkV(c, rt->iterV);
  if (rt->hasFlags && !rt->flagsIsSgpr) rtMarkV(c, rt->flagsV);
  if (rt->maskKind == 1) rtMarkS(c, rt->maskVal);

  const char *maskExpr = (rt->maskKind == 0)
      ? tmp(c, "0x%xu", rt->maskVal)
      : tmp(c, rt->maskLow ? "(s%u & 0xffu)" : "((s%u >> 24) & 0xffu)", rt->maskVal);
  const char *have = c->rtNative ? "ok" : "hw";
  // H3: Preserve exact 64-bit rayCull semantics (no unintended dynamic cull fallback on 64-bit).
  int cullMode = rt->is32 ? (rt->hasRayCull ? rt->rayCull : 0) : rt->rayCull;

  if (!rt->is32) {
    rtMarkS(c, rt->tlasLoS);
    rtMarkS(c, rt->tlasHiS);
    textAdd(&c->body,
      "const device GpuRtTlasEntry *rt_tlas_%d_ = g_rt_lookup((ulong(s%u) | (ulong(s%u) << 32)), env);\n"
      "%s"
      "const device GpuRtInstMeta *rt_meta_%d_ = rt_%s_%d_ ? (const device GpuRtInstMeta *)rt_tlas_%d_->inst_meta_gpu : nullptr;\n"
      "const uint rt_icnt_%d_ = rt_%s_%d_ ? rt_tlas_%d_->inst_count : 0u;\n"
      "uint rt_flags0_%d_ = %s;\n"
      "%s"
      "if (rt_%s_%d_ && m126%s) {\n"
      "  %srt_tlas_%d_, float3(as_type<float>(v%u), as_type<float>(v%u), as_type<float>(v%u)), "
      "float3(as_type<float>(v%u), as_type<float>(v%u), as_type<float>(v%u)), %s, as_type<float>(v%u), %s, %d)%s;\n",
      id, rt->tlasLoS, rt->tlasHiS,
      rtHwText(c, id),
      id, have, id, id,
      id, have, id, id,
      id, rt->hasFlags ? tmp(c, "v%u", rt->flagsV) : "0u",
      rt->onlyHit ? "" : c->rtBranch ? tmp(c, "rt_c_ = RtCand{};\n%s", rtQuery(c, id)) : rtQuery(c, id),   // nothing of the last walk's candidate lives on
      have, id, rt->onlyHit ? tmp(c, " && as_type<float>(v%u) > 0.0f", rt->tmaxV) : "",
      rt->onlyHit ? "if (g_rt_any(" : rtStart(c, id), id,
      rt->origV[0], rt->origV[1], rt->origV[2],
      rt->dirV[0], rt->dirV[1], rt->dirV[2],
      rt->hasTminV ? tmp(c, "as_type<float>(v%u)", rt->tminV) : "0.0f",
      rt->tmaxV, maskExpr, cullMode, rt->onlyHit ? tmp(c, ") v%u = 8u", rt->hitV) : "");
    if (rt->onlyHit) rtMarkV(c, rt->hitV);
    if (rt->hasTimeout) textAdd(&c->body, "  v%u = 0u;\n", rt->timeoutV);
    if (rt->hasIter) textAdd(&c->body, "  v%u = 1u;\n", rt->iterV);
    textAdd(&c->body, "}\n");
    return;
  }

  rtMarkS(c, rt->tlasBaseS);
  rtMarkS(c, rt->activeMaskS);
  const char *tminExpr = rt->hasTminV ? tmp(c, "as_type<float>(v%u)", rt->tminV) : "0.0f";
  const char *validRange = rt->hasTminV
      ? tmp(c, "(as_type<float>(v%u) > 0.0f) && (as_type<float>(v%u) < as_type<float>(v%u))", rt->tmaxV, rt->tminV, rt->tmaxV)
      : tmp(c, "(as_type<float>(v%u) > 0.0f)", rt->tmaxV);
  textAdd(&c->body,
    "const device GpuRtTlasEntry *rt_tlas_%d_ = g_rt_lookup((ulong(s%u) << 8), env);\n"
    "%s"
    "const device GpuRtInstMeta *rt_meta_%d_ = rt_%s_%d_ ? (const device GpuRtInstMeta *)rt_tlas_%d_->inst_meta_gpu : nullptr;\n"
    "const uint rt_icnt_%d_ = rt_%s_%d_ ? rt_tlas_%d_->inst_count : 0u;\n"
    "const bool rt_outer_m_%d_ = m126;\n"
    "const uint rt_outer_s_%d_ = BALLOT(m126);\n"
    "bool rt_active_%d_ = m126 && (((s%u >> LANE) & 1u) != 0u) && %s%s;\n"
    "bool rt_hit_%d_ = false, rt_cur_%d_ = false;\n"
    "uint rt_wf_%d_ = 0u, rt_r0_%d_ = 0u, rt_r1_%d_ = 0u, rt_r2_%d_ = 0u, rt_r3_%d_ = 0u;\n"
    "uint rt_nt_%d_ = 7u, rt_cn_%d_ = 0u, rt_in_%d_ = 0u, rt_tn_%d_ = 0u, rt_fl_%d_ = 0u;\n"
    "uint4 rt_mw_%d_ = uint4(0u);\n"
    "float rt_prev_t_%d_ = as_type<float>(v%u);\n"
    "%s"
    "if (rt_hw_%d_ && rt_active_%d_) {\n"
    "  %srt_tlas_%d_, float3(as_type<float>(%c%u), as_type<float>(%c%u), as_type<float>(%c%u)), "
    "float3(as_type<float>(%c%u), as_type<float>(%c%u), as_type<float>(%c%u)), %s, as_type<float>(v%u), %s, %d);\n"
    "}\n",
    id, rt->tlasBaseS,
    rtHwText(c, id),
    id, have, id, id,
    id, have, id, id,
    id,
    id,
    id, rt->activeMaskS, validRange, rtOk(c, id),
    id, id,
    id, id, id, id, id,
    id, id, id, id, id,
    id,
    id, rt->tmaxV,
    rtQuery(c, id),
    id, id,
    rtStart(c, id), id,
    rt->origIsSgpr[0] ? 's' : 'v', rt->origV[0],
    rt->origIsSgpr[1] ? 's' : 'v', rt->origV[1],
    rt->origIsSgpr[2] ? 's' : 'v', rt->origV[2],
    rt->dirIsSgpr[0]  ? 's' : 'v', rt->dirV[0],
    rt->dirIsSgpr[1]  ? 's' : 'v', rt->dirV[1],
    rt->dirIsSgpr[2]  ? 's' : 'v', rt->dirV[2],
    tminExpr, rt->tmaxV, maskExpr, cullMode);
  if (rt->hasTimeout) {
    textAdd(&c->body, "if (rt_hw_%d_ && m126) { v%u = 0u; }\n", id, rt->timeoutV);
  }
}

void rtEmitLoopTop(C *c, const RtLoop *rt) {
  int id = rt->id;
  if (rt->onlyHit) { textAdd(&c->body, "const bool rt_hit_%d_ = false;\n", id); return; }
  int opqMode = rt->forceNonOpaque ? 2 : (rt->forceOpaque ? 1 : 0);
  int cullMode = rt->is32 ? (rt->hasRayCull ? rt->rayCull : 0) : rt->rayCull;
  rtMarkM(c, R_EXEC);
  rtMarkS(c, R_EXEC);
  if (!rt->is32) {
    for (unsigned k = 0; k < 4u; k++) rtMarkV(c, rt->resV + k);
    for (int k = 0; k < rt->metaWords; k++) rtMarkV(c, rt->metaW0V + (unsigned)k);
    rtMarkV(c, rt->ntypeV); rtMarkV(c, rt->curNodeV);
    rtMarkV(c, rt->stateV); rtMarkV(c, rt->tmaxV);
    if (rt->hasInstNode) rtMarkV(c, rt->instNodeV);
    if (rt->hasTriNode) rtMarkV(c, rt->triNodeV);
    if (rt->hasFlags) rtMarkV(c, rt->flagsV);
    rtMarkM(c, rt->triEntryM); rtMarkS(c, rt->triEntryM);
    rtMarkM(c, rt->savedM);    rtMarkS(c, rt->savedM);
    if (c->rtTopKnown) for (int l = 0; l < RT_LOOPS; l++) if (c->rtPlanned[rt->header >> 6 & 63] >> (rt->header & 63) & 1u && c->rtPlanOf[l] == rt->header) {
      for (unsigned v = 0; v < 256u; v++) if (c->usesV[v] && !(c->rtTopLive[l][v >> 6] >> (v & 63u) & 1u)) textAdd(&c->body, "v%u = 0u;\n", v);
      break;
    }
    textAdd(&c->body, rpRt(c,
      "float rt_prev_t_%d_ = as_type<float>(v%u);\n"
      "bool rt_hit_%d_ = false;\n"
      "if (rt_hw_%d_) {\n"
      "  rt_hit_%d_ = m126%s && %s;\n"
      "  if (rt_hit_%d_) {\n"
      "    uint rt_inst_%d_ = 0u, rt_tri_%d_ = 0u, rt_fl_%d_ = rt_flags0_%d_;\n"
      "    uint4 rt_mw_%d_ = uint4(0u);\n"
      "%s"
      "    g_rt_fill_cand(%s, rt_meta_%d_, rt_icnt_%d_, bvh_win_, rt_flags0_%d_, %d, %d, "
      "v%u, v%u, v%u, v%u, v%u, v%u, rt_inst_%d_, rt_tri_%d_, rt_mw_%d_, rt_fl_%d_);\n"
      "    v%u = rt_mw_%d_.x;\n"),
      id, rt->tmaxV,
      id,
      id,
      id, rtOk(c, id), rtNext(c, rt),
      id,
      id, id, id, id,
      id,
      rt->hasStateM ? "" : tmp(c, "    v%u = 3u;\n", rt->stateV),
      rtCand(c, id), id, id, id, cullMode, opqMode,
      rt->resV, rt->resV + 1u, rt->resV + 2u, rt->resV + 3u,
      rt->ntypeV, rt->curNodeV, id, id, id, id,
      rt->metaW0V, id);
    if (c->rtNative)
      textAdd(&c->body, "    %s", c->rtWords && c->rtFew ? tmp(c, "rt_hc_ = g_rt_hitof(rt_tlas_%d_, rt_meta_%d_, rt_icnt_%d_, rt_c_.iid, rt_c_.gid, rt_c_.pid);\n", id, id, id)
              : tmp(c, "%srt_tlas_%d_, rt_meta_%d_, rt_icnt_%d_, rt_c_.iid, rt_inst_%d_, rt_tri_%d_, rt_mw_%d_);\n", c->rtWords ? "rt_hc_ = g_rt_hitof(" : "g_rt_note(rt_seen_[0], ", id, id, id, id, id, id));
    if (rt->metaWords >= 4) {
      textAdd(&c->body,
        "    v%u = rt_mw_%d_.y; v%u = rt_mw_%d_.z; v%u = rt_mw_%d_.w;\n",
        rt->metaW0V + 1u, id, rt->metaW0V + 2u, id, rt->metaW0V + 3u, id);
    }
    if (rt->hasInstNode) textAdd(&c->body, "    v%u = rt_inst_%d_;\n", rt->instNodeV, id);
    if (rt->hasTriNode)  textAdd(&c->body, "    v%u = rt_tri_%d_;\n", rt->triNodeV, id);
    if (rt->hasFlags)    textAdd(&c->body, "    v%u = rt_fl_%d_;\n", rt->flagsV, id);
    textAdd(&c->body,
      "  } else if (m126) {\n"
      "    %sv%u = 7u;\n"
      "  }\n",
      rt->hasStateM ? "" : tmp(c, "v%u = 0u; ", rt->stateV), rt->ntypeV);
    if (rt->hasStateM) {
      rtMarkM(c, rt->stateM); rtMarkS(c, rt->stateM);
      textAdd(&c->body, "  m%u = rt_hit_%d_;\n", rt->stateM, id);
      rtMaskNumber(c, rt->stateM, blockLeaveTarget(c, rt->phase2Block));
    }
    textAdd(&c->body, "  m%u = rt_hit_%d_;%s", rt->triEntryM, id, c->wave64 ? "\n" : "");
    if (!c->wave64) textAdd(&c->body, " s%u = BALLOT(m%u);\n", rt->triEntryM, rt->triEntryM);
    textAdd(&c->body, "  m%u = m126;%s", rt->savedM, c->wave64 ? "\n" : "");
    if (!c->wave64) textAdd(&c->body, " s%u = BALLOT(m%u);\n", rt->savedM, rt->savedM);
    if (c->wave64) rtMaskNumber(c, rt->triEntryM, rt->triCheckBlock);
    if (c->wave64) rtMaskNumber(c, rt->savedM, blockLeaveTarget(c, rt->phase2Block));
    textAdd(&c->body, "}\n");
    return;
  }

  rtMarkV(c, rt->tmaxV);
  textAdd(&c->body, rpRt(c,
    "if (rt_hw_%d_) {\n"
    "  rt_hit_%d_ = rt_active_%d_ && %s;\n"
    "  rt_active_%d_ = rt_hit_%d_;\n"
    "  if (!ANY(rt_hit_%d_)) { m126 = rt_outer_m_%d_; s126 = rt_outer_s_%d_; break; }\n"
    "  rt_prev_t_%d_ = as_type<float>(v%u);\n"
    "  rt_wf_%d_ = BALLOT(rt_hit_%d_);\n"
    "  if (rt_hit_%d_) {\n"
    "    g_rt_fill_cand(%s, rt_meta_%d_, rt_icnt_%d_, bvh_win_, 0u, %d, %d, "
    "rt_r0_%d_, rt_r1_%d_, rt_r2_%d_, rt_r3_%d_, rt_nt_%d_, rt_cn_%d_, rt_in_%d_, rt_tn_%d_, rt_mw_%d_, rt_fl_%d_);\n"
    "%s"
    "  }\n"
    "}\n"),
    id,
    id, id, rtNext(c, rt),
    id, id,
    id, id, id,
    id, rt->tmaxV,
    id, id,
    id,
    rtCand(c, id), id, id, cullMode, opqMode,
    id, id, id, id, id, id, id, id, id, id,
    c->rtWords && c->rtFew ? tmp(c, "    rt_hc_ = g_rt_hitof(rt_tlas_%d_, rt_meta_%d_, rt_icnt_%d_, rt_c_.iid, rt_c_.gid, rt_c_.pid);\n", id, id, id)
      : c->rtNative ? tmp(c, "    %srt_tlas_%d_, rt_meta_%d_, rt_icnt_%d_, rt_c_.iid, rt_in_%d_, rt_tn_%d_, rt_mw_%d_);\n",
                            c->rtWords ? "rt_hc_ = g_rt_hitof(" : "g_rt_note(rt_seen_[0], ", id, id, id, id, id, id) : "");
}

void rtEmitInnerTop(C *c, const RtLoop *rt) {
  if (!rt->is32) return;
  int id = rt->id;
  rtMarkM(c, R_EXEC);
  rtMarkS(c, R_EXEC);
  for (unsigned k = 0; k < 4u; k++) rtMarkV(c, rt->resV + k);
  for (int k = 0; k < rt->metaWords; k++) rtMarkV(c, rt->metaW0V + (unsigned)k);
  rtMarkV(c, rt->ntypeV); rtMarkV(c, rt->curNodeV);
  if (rt->hasTriNode) rtMarkV(c, rt->triNodeV);
  if (rt->hasFlags && !rt->flagsIsSgpr) rtMarkV(c, rt->flagsV);
  if (rt->acceptFirstHit) rtMarkV(c, rt->stateV);

  textAdd(&c->body,
    "if (rt_hw_%d_) {\n"
    "  if (rt_wf_%d_ == 0u) { m126 = rt_outer_m_%d_; s126 = rt_outer_s_%d_; break; }\n",
    id, id, id, id);
  if (rt->needWaterfall) {
    if (rt->laneWise) textAdd(&c->body,
      "  const uint rt_winst_%d_ = rt_in_%d_;\n"   // each lane tests its own hit (rtLaneTest)
      "  rt_cur_%d_ = rt_hit_%d_;\n"
      "  rt_wf_%d_ = 0u;\n",
      id, id, id, id, id);
    else textAdd(&c->body,
      "  uint rt_wfirst_%d_ = ctz(rt_wf_%d_);\n"
      "  uint rt_winst_%d_ = SHUFFLE(rt_in_%d_, (rt_wfirst_%d_ & 31u));\n"
      "  rt_cur_%d_ = rt_hit_%d_ && (rt_in_%d_ == rt_winst_%d_);\n"
      "  rt_wf_%d_ &= ~BALLOT(rt_cur_%d_);\n",
      id, id,
      id, id, id,
      id, id, id, id,
      id, id);
    if (rt->needInstNodeS) {
      rtMarkS(c, rt->instNodeS);
      textAdd(&c->body, "  s%u = rt_winst_%d_;\n", rt->instNodeS, id);
    }
    if (rt->needInstOffS) {
      rtMarkS(c, rt->instOffLoS);
      rtMarkS(c, rt->instOffHiS);
      textAdd(&c->body,
        "  { ulong rt_io_%d_ = ulong(rt_winst_%d_ >> 3) << 6; s%u = uint(rt_io_%d_); s%u = uint(rt_io_%d_ >> 32); }\n",
        id, id, rt->instOffLoS, id, rt->instOffHiS, id);
    }
    if (rt->flagsIsSgpr) {
      rtMarkS(c, rt->flagsS);
      if (rt->laneWise) textAdd(&c->body, "  s%u = rt_fl_%d_;\n", rt->flagsS, id);
      else textAdd(&c->body, "  s%u = SHUFFLE(rt_fl_%d_, (rt_wfirst_%d_ & 31u));\n", rt->flagsS, id, id);
    }
  } else {
    textAdd(&c->body,
      "  rt_cur_%d_ = rt_hit_%d_;\n"
      "  rt_wf_%d_ = 0u;\n",
      id, id, id);
  }
  const char comp = "xyzw"[rt->metaComp & 3];
  textAdd(&c->body,
    "  if (rt_cur_%d_) {\n"
    "    v%u = rt_r0_%d_; v%u = rt_r1_%d_; v%u = rt_r2_%d_; v%u = rt_r3_%d_;\n"
    "    v%u = rt_nt_%d_; v%u = rt_cn_%d_; v%u = rt_mw_%d_.%c;\n",
    id,
    rt->resV, id, rt->resV + 1u, id, rt->resV + 2u, id, rt->resV + 3u, id,
    rt->ntypeV, id, rt->curNodeV, id, rt->metaW0V, id, comp);
  if (rt->metaWords >= 4) {
    textAdd(&c->body,
      "    v%u = rt_mw_%d_.y; v%u = rt_mw_%d_.z; v%u = rt_mw_%d_.w;\n",
      rt->metaW0V + 1u, id, rt->metaW0V + 2u, id, rt->metaW0V + 3u, id);
  }
  if (rt->hasTriNode) textAdd(&c->body, "    v%u = rt_tn_%d_;\n", rt->triNodeV, id);
  if (rt->hasFlags && !rt->flagsIsSgpr) textAdd(&c->body, "    v%u = rt_fl_%d_;\n", rt->flagsV, id);
  if (rt->acceptFirstHit) textAdd(&c->body, "    v%u = 3u;\n", rt->stateV);
  textAdd(&c->body,
    "  }\n"
    "  m126 = rt_cur_%d_;\n"
    "  s126 = BALLOT(m126);\n"
    "}\n",
    id);
}

void rtEmitTriMerge(C *c, const RtLoop *rt) {
  if (rt->onlyHit) return;
  int id = rt->id;
  const int kept = c->rtWords ? rtKeptNo(c, rt->header) : -1;
  rtMarkV(c, rt->tmaxV);
  if (!rt->is32) {
    rtMarkV(c, rt->ntypeV);
    if (rt->acceptFirstHit) rtMarkV(c, rt->stateV);
    textAdd(&c->body,
      "if (rt_hw_%d_) {\n"
      "  if (rt_hit_%d_) {\n"
      "    if (as_type<float>(v%u) < rt_prev_t_%d_) %s;\n",
      id, id, rt->tmaxV, id, rtCommit(c, id));
    if (c->rtNative && !c->rtWords)
      textAdd(&c->body, "    if (as_type<float>(v%u) < rt_prev_t_%d_) rt_seen_[RT_KEEPS_%d_] = rt_seen_[0];\n", rt->tmaxV, id, rt->seq);
    if (kept >= 0) textAdd(&c->body, "    if (as_type<float>(v%u) < rt_prev_t_%d_) rt_hk_%d_ = rt_hc_;\n", rt->tmaxV, id, kept);
    if (rt->acceptFirstHit) {
      textAdd(&c->body, "    if (v%u != 3u) %s;\n", rt->stateV, rtAbort(c, id));
    }
    textAdd(&c->body,
      "    v%u = 7u;\n"
      "  }\n"
      "}\n",
      rt->ntypeV);
    return;
  }

  rtMarkM(c, R_EXEC);
  rtMarkS(c, R_EXEC);
  if (rt->acceptFirstHit) rtMarkV(c, rt->stateV);
  // Note: structure.c emits leave(s, rt->innerHeader) and closes the `if (rt_hw_%d_) {` brace immediately after.
  textAdd(&c->body,
    "if (rt_hw_%d_) {\n"
    "  if (rt_cur_%d_) {\n"
    "    if (as_type<float>(v%u) < rt_prev_t_%d_) {\n"
    "      %s;\n"
    "      rt_prev_t_%d_ = as_type<float>(v%u);\n"
    "%s"
    "    }\n",
    id, id, rt->tmaxV, id, rtCommit(c, id), id, rt->tmaxV,
    c->rtNative && !c->rtWords ? tmp(c, "      rt_seen_[RT_KEEPS_%d_] = rt_seen_[0];\n", rt->seq) : kept >= 0 ? tmp(c, "      rt_hk_%d_ = rt_hc_;\n", kept) : "");
  if (rt->acceptFirstHit) {
    textAdd(&c->body,
      "    if (v%u != 3u) { %s; rt_active_%d_ = false; }\n",
      rt->stateV, rtAbort(c, id), id);
  }
  textAdd(&c->body,
    "  }\n"
    "  m126 = rt_outer_m_%d_;\n"
    "  s126 = rt_outer_s_%d_;\n",
    id, id);
}

static void addIndented(Text *t, const char *by, const char *lines) {
  for (const char *e; *lines; lines = e) { e = strchr(lines, '\n') + 1; textAdd(t, "%s%.*s", by, (int)(e - lines), lines); }
}
void rtEmitHelpers(C *c, Text *t) {
  static const char guestCand[] =
    "    uint base = (im.blas_geom_bases != 0ul && gid < im.blas_geom_count) ? ((const device uint *)im.blas_geom_bases)[gid] : 0u;\n"
    "    if (im.blas_prim_ptrs != 0ul && base + pid < im.blas_total_tris) {\n"
    "      uint p = ((const device uint *)im.blas_prim_ptrs)[base + pid];\n"
    "      if (p != 0u) tp = p;\n"
    "    }\n"
    "    ulong blas_va = ulong(im.blas_base_shr8) << 8;\n"
    "    if (blas_va >= 0x10000ul && tp >= 8u) {\n"
    "      ulong addr = (blas_va + (ulong(tp >> 3) << 6) + 0x30ul) & 0xfffffffffful;\n"
    "      mw = *(const device uint4 *)(addr + win[uint(addr >> 30)]);\n"
    "    }\n"
    "  }\n";
  // --hw-rt only: no guest node exists behind a hit unless the structure was read from a prebuilt one. A map entry
  // with bit 31 is geometry << 17 | primitive (exec_rt_direct.inc rt_finish_direct), geometry 1 starts at the opaque
  // count (blas_geom_count), and the handles are made up: instance (((iid + 1) * 2) << 3) | 6 (its node is 128 bytes), triangle (map index + 1) << 3.
  // Their node addresses are only ever answered by g_rt_word, never read.
  static const char nativeCand[] =
    "    if (ip == 0xffffffffu) ip = ((2u * iid + 2u) << 3) | 6u;\n"
    "    uint at = (gid != 0u ? im.blas_geom_count : 0u) + pid;\n"
    "    if (im.blas_prim_ptrs != 0ul && at < im.blas_total_tris) {\n"
    "      uint p = ((const device uint *)im.blas_prim_ptrs)[at];\n"
    "      if ((p & 0x80000000u) != 0u) {\n"
    "        uint prim = p & 0x1ffffu, opaque = (gid == 0u && (im.pad & 2ul) != 0ul) ? 1u : 0u;\n"
    "        tp = (at + 1u) << 3;\n"
    "        mw = uint4((((p >> 17) & 0x3fffu) << 8) | opaque, prim, prim, 0x09090909u);\n"
    "      } else if (p >= 8u) {\n"
    "        tp = p;\n"
    "        ulong addr = ((ulong(im.blas_base_shr8) << 8) + (ulong(tp >> 3) << 6) + 0x30ul) & 0xfffffffffful;\n"
    "        mw = *(const device uint4 *)(addr + win[uint(addr >> 30)]);\n"
    "      }\n"
    "    }\n"
    "  }\n";
  textAdd(t, "%s", rpRt(c,
    "struct GpuRtInstMeta {\n"
    "  uint inst_node_ptr, word0, word1, blas_base_shr8;\n"
    "  ulong blas_prim_ptrs, blas_geom_bases;\n"
    "  uint blas_geom_count, blas_total_tris;\n"
    "  ulong pad;\n"
    "};\n"
    "struct GpuRtTlasEntry {\n"
    "  ulong guest_va, mtl_res_id, inst_meta_gpu;\n"
    "  uint inst_count, flags;\n"
    "  ulong generation, pad;\n"
    "};\n"
    "struct GpuRtTable {\n"
    "  uint count, enabled;\n"
    "  ulong blas_hash_gpu, pad0, pad1;\n"
    "  GpuRtTlasEntry tlas[64];\n"
    "};\n"
    "inline const device GpuRtTlasEntry *g_rt_lookup(ulong tlas_va, constant gpuEnv &env) {\n"
    "  if (env.scratch == 0ul) return nullptr;\n"
    "  const device GpuRtTable *tab = (const device GpuRtTable *)env.scratch;\n"
    "  if (!tab->enabled) return nullptr;\n"
    "  ulong key = tlas_va & 0xffffffff00ul;\n"
    "  uint n = min(tab->count, 64u);\n"
    "  for (uint i = 0u; i < n; i++) {\n"
    "    if (tab->tlas[i].guest_va == key && (tab->tlas[i].flags & "));
  // One unresolved instance is masked out, clears VALID (1) and leaves HAS_META (2); every invalidation writes 0. With a
  // complete guest structure beside it, not VALID means walk that one. Here nothing else exists: trace what there is.
  textAdd(t, "%s", c->rtNative ? "2u" : "1u");
  textAdd(t, "%s", rpRt(c,
    ") && tab->tlas[i].mtl_res_id != 0ul && tab->tlas[i].inst_meta_gpu != 0ul)\n"
    "      return &tab->tlas[i];\n"
    "  }\n"
    "  return nullptr;\n"
    "}\n"
    "inline void g_rt_init_query(\n"
    "    thread metal::raytracing::intersection_query<metal::raytracing::triangle_data, metal::raytracing::instancing> &iq,\n"
    "    const device GpuRtTlasEntry *te, float3 orig, float3 dir, float tmin, float tmax, uint mask, int ray_cull) {\n"
    "  metal::raytracing::intersection_params ip;\n"
    "  ip.assume_geometry_type(metal::raytracing::geometry_type::triangle);\n"
    "  ip.force_opacity(metal::raytracing::forced_opacity::non_opaque);\n"
    "  if (ray_cull > 0) ip.set_triangle_cull_mode(metal::raytracing::triangle_cull_mode::back);\n"
    "  else if (ray_cull < 0) ip.set_triangle_cull_mode(metal::raytracing::triangle_cull_mode::front);\n"
    "  metal::raytracing::instance_acceleration_structure tlas =\n"
    "      *(const device metal::raytracing::instance_acceleration_structure *)&te->mtl_res_id;\n"
    "  float rmin = (tmin > 0.0f) ? (tmin * 0.999999f) : 0.0f;\n"
    "  float rmax = (tmax > 0.0f) ? tmax : 0.0f;\n"
    "  iq.reset(metal::raytracing::ray(orig, dir, rmin, rmax), tlas, mask, ip);\n"
    "}\n"));
  // The question a whole loop comes down to (rtOnlyHit). Its test is t < tmax, and Metal leaves out a triangle at exactly the end of the ray. Only asked with tmax > 0.
  if (c->onlyHits)
    textAdd(t, "%s",
      "inline bool g_rt_any(const device GpuRtTlasEntry *te, float3 o, float3 d, float lo, float hi, uint mask, int cull) {\n"
      "  metal::raytracing::intersector<metal::raytracing::triangle_data, metal::raytracing::instancing> i;\n"
      "  i.assume_geometry_type(metal::raytracing::geometry_type::triangle);\n"
      "  i.force_opacity(metal::raytracing::forced_opacity::opaque);\n"
      "  i.accept_any_intersection(true);\n"
      "  if (cull > 0) i.set_triangle_cull_mode(metal::raytracing::triangle_cull_mode::back);\n"
      "  else if (cull < 0) i.set_triangle_cull_mode(metal::raytracing::triangle_cull_mode::front);\n"
      "  auto h = i.intersect(metal::raytracing::ray(o, d, lo, hi), *(const device metal::raytracing::instance_acceleration_structure *)&te->mtl_res_id, mask);\n"
      "  return h.type == metal::raytracing::intersection_type::triangle;\n"
      "}\n");
  // The nearest triangle of all comes from the ray unit in one go, taken for solid. Only if the program refuses it (a hole in a leaf) does the ray go on from there, and the program sees each
  // triangle, as before. The console hands triangles out in no particular order, so the program's answer can't depend on those behind the one it takes.
  if (c->rtNative) {
    const char *ai = c->rtBranch ? "XN_AI " : "";
    static const char nearest[] =
      "metal::raytracing::intersector<metal::raytracing::triangle_data, metal::raytracing::instancing> i;\n"
      "i.assume_geometry_type(metal::raytracing::geometry_type::triangle);\n"
      "i.force_opacity(metal::raytracing::forced_opacity::opaque);\n"
      "i.accept_any_intersection(any);\n"
      "if (w.cull > 0) i.set_triangle_cull_mode(metal::raytracing::triangle_cull_mode::back);\n"
      "else if (w.cull < 0) i.set_triangle_cull_mode(metal::raytracing::triangle_cull_mode::front);\n"
      "auto h = i.intersect(metal::raytracing::ray(w.o, w.d, w.lo, w.hi), *(const device metal::raytracing::instance_acceleration_structure *)&w.te->mtl_res_id, w.mask);\n"
      "if (h.type != metal::raytracing::intersection_type::triangle) { w.st = 3u; return false; }\n"
      "c.t = h.distance; c.b = h.triangle_barycentric_coord; c.front = h.triangle_front_facing; c.iid = h.user_instance_id; c.gid = h.geometry_id; c.pid = h.primitive_id;\n"
      "w.st = 1u; return true;\n";
    textAdd(t, "%s%s",
      "struct RtCand { float t; float2 b; bool front; uint iid, gid, pid; };\n"
      "struct RtWalk { float3 o, d; float lo, hi; uint mask; int cull; const device GpuRtTlasEntry *te; uint st; uint3 no; };\n",   // st 0: nothing asked yet, 1: the nearest is with the program, 2: one by one, 3: over
      ai);
    textAdd(t, "%s",
      "inline void g_rt_start(thread RtWalk &w, const device GpuRtTlasEntry *te, float3 o, float3 d, float lo, float hi, uint mask, int cull) {\n"
      "  w.o = o; w.d = d; w.lo = lo > 0.0f ? lo * 0.999999f : 0.0f; w.hi = hi > 0.0f ? hi : 0.0f; w.mask = mask; w.cull = cull; w.te = te; w.st = 0u;\n"
      "}\n");
    // One function, or (SHADER_OPT_RT_BRANCH) the nearest triangle and the way on from a refused one apart, for the turns that rt_more.c writes one after the other.
    if (c->rtBranch) { textAdd(t, "XN_AI inline bool g_rt_first(thread RtWalk &w, thread RtCand &c, bool any) {\n"); addIndented(t, "  ", nearest); textAdd(t, "}\ninline bool g_rt_again("); }
    else textAdd(t, "inline bool g_rt_next(");
    textAdd(t, "thread RtWalk &w, thread metal::raytracing::intersection_query<metal::raytracing::triangle_data, metal::raytracing::instancing> &iq, thread RtCand &c, bool any, bool each) {\n");
    if (!c->rtBranch) { textAdd(t, "  if (w.st == 0u && !each) {\n"); addIndented(t, "    ", nearest); textAdd(t, "  }\n"); }
    textAdd(t, "%s%s%s",
      "  if (w.st <= 1u) {\n"   // from just before the refused one: another may lie at the same distance
      , c->p->forms & SHADER_FORM_RT_ALL ? "    if (!any && !each)" : "    if (!any)", " w.lo = max(w.lo, as_type<float>(max(as_type<uint>(c.t), 1u) - 1u));\n"
      "    metal::raytracing::intersection_params ip;\n"
      "    ip.assume_geometry_type(metal::raytracing::geometry_type::triangle);\n"
      "    ip.force_opacity(metal::raytracing::forced_opacity::non_opaque);\n"
      "    if (w.cull > 0) ip.set_triangle_cull_mode(metal::raytracing::triangle_cull_mode::back);\n"
      "    else if (w.cull < 0) ip.set_triangle_cull_mode(metal::raytracing::triangle_cull_mode::front);\n"
      "    iq.reset(metal::raytracing::ray(w.o, w.d, w.lo, w.hi), *(const device metal::raytracing::instance_acceleration_structure *)&w.te->mtl_res_id, w.mask, ip);\n"
      "    if (!each) w.no = uint3(c.iid, c.gid, c.pid);\n    w.st = 2u;\n"
      "  }\n"
      "  if (w.st != 2u) return false;\n"
      // The ray starts again just before the refused triangle, so the query hands that one out once more. The program has seen it, and the console shows it a triangle once.
      "  do { if (!iq.next()) { w.st = 3u; return false; } }\n"
      "  while (!each && all(uint3(iq.get_candidate_user_instance_id(), iq.get_candidate_geometry_id(), iq.get_candidate_primitive_id()) == w.no));\n"
      "  c.t = iq.get_candidate_triangle_distance(); c.b = iq.get_candidate_triangle_barycentric_coord(); c.front = iq.is_candidate_triangle_front_facing();\n"
      "  c.iid = iq.get_candidate_user_instance_id(); c.gid = iq.get_candidate_geometry_id(); c.pid = iq.get_candidate_primitive_id();\n"
      "  return true;\n"
      "}\n");
    if (c->rtBranch) textAdd(t,
      "inline bool g_rt_next(thread RtWalk &w, thread metal::raytracing::intersection_query<metal::raytracing::triangle_data, metal::raytracing::instancing> &iq, thread RtCand &c, bool any, bool each) {\n"
      "  return w.st == 0u && !each ? g_rt_first(w, c, any) : g_rt_again(w, iq, c, any, each);\n"
      "}\n");
    textAdd(t, "%s%s%s%s", ai,
      "inline void g_rt_commit(thread RtWalk &w, thread metal::raytracing::intersection_query<metal::raytracing::triangle_data, metal::raytracing::instancing> &iq) {\n"
      "  if (w.st == 1u) w.st = 3u; else if (w.st == 2u) iq.commit_triangle_intersection();\n"
      "}\n", ai,
      "inline void g_rt_fill_cand(\n"
      "    thread const RtCand &cand,\n");
  } else textAdd(t, "%s",
    "inline void g_rt_fill_cand(\n"
    "    thread const metal::raytracing::intersection_query<metal::raytracing::triangle_data, metal::raytracing::instancing> &iq,\n");
  textAdd(t, "%s", rpRt(c,
    "    const device GpuRtInstMeta *meta_arr, uint inst_count, constant ulong *win, uint flags0, int ray_cull, int opq_mode,\n"
    "    thread uint &r0, thread uint &r1, thread uint &r2, thread uint &r3,\n"
    "    thread uint &ntype, thread uint &cur_node, thread uint &inst_node, thread uint &tri_node,\n"
    "    thread uint4 &meta_w, thread uint &flags_out) {\n"));
  if (c->rtNative) textAdd(t, "%s",
    "  float ct = cand.t; float2 cb = cand.b; bool cff = cand.front; uint iid = cand.iid, gid = cand.gid, pid = cand.pid;\n");
  else textAdd(t, "%s",
    "  float ct = iq.get_candidate_triangle_distance();\n"
    "  float2 cb = iq.get_candidate_triangle_barycentric_coord();\n"
    "  bool cff = iq.is_candidate_triangle_front_facing();\n"
    "  uint iid = iq.get_candidate_instance_id();\n"
    "  uint gid = iq.get_candidate_geometry_id();\n"
    "  uint pid = iq.get_candidate_primitive_id();\n");
  textAdd(t, "%s", rpRt(c,
    "  uint ip = 0u, tp = 8u, iw1 = 0u;\n"
    "  uint4 mw = uint4((gid << 8) | 1u, pid, pid, 0x09090909u);\n"
    "  if (meta_arr != nullptr && iid < inst_count) {\n"
    "    const device GpuRtInstMeta &im = meta_arr[iid];\n"
    "    ip = im.inst_node_ptr;\n"
    "    iw1 = im.word1;\n"));
  textAdd(t, "%s", rpRt(c, c->rtNative ? nativeCand : guestCand));
  textAdd(t, "%s", rpRt(c,
    "  uint ifl = iw1 >> 24;\n"
    "  int c_ = (int(((ifl ^ 1u) & 3u) << 30)) >> 30;\n"
    "  c_ = c_ * (c_ & 1);\n"
    "  uint cull = (uint(ray_cull * c_) & 3u) << 2;\n"
    "  uint opq = (opq_mode == 2) ? 0x20u : (opq_mode == 1) ? 0x10u : (((ifl >> 2) & 3u) << 4);\n"
    "  uint fl = (flags0 & ~0xffffffbeu) | (ifl & 2u) | cull | opq | ((iw1 << 7) & 0x7fffff80u);\n"
    "  bool det_pos = cff ^ (((fl >> 1) & 1u) != 0u);\n"
    "  float det = det_pos ? 1.0f : -1.0f;\n"
    "  uint tid = mw.w >> (8u * (tp & 3u));\n"
    "  uint b0 = tid & 3u, b1 = (tid >> 2u) & 3u;\n"
    "  float w0 = 1.0f - cb.x - cb.y;\n"
    "  float br0 = b0 == 0u ? w0 : b0 == 1u ? cb.x : b0 == 2u ? cb.y : 0.0f;\n"
    "  float br1 = b1 == 0u ? w0 : b1 == 1u ? cb.x : b1 == 2u ? cb.y : 0.0f;\n"
    "  r0 = as_type<uint>(ct * det);\n"
    "  r1 = as_type<uint>(det);\n"
    "  r2 = as_type<uint>(br0 * det);\n"
    "  r3 = as_type<uint>(br1 * det);\n"
    "  ntype = tp & 7u;\n"
    "  cur_node = tp;\n"
    "  inst_node = ip;\n"
    "  tri_node = tp;\n"
    "  meta_w = mw;\n"
    "  flags_out = fl;\n"
    "}\n"));
  if (!c->rtNative) return;
  // What a hit's shader code reads back of the two nodes. Instance node: +0x00 the three rows of its object to world
  // transform, +0x30 ID and mask, +0x34 contribution and flags, +0x3c the BLAS address >> 8, +0x70 its index. Triangle
  // node (of a made-up handle, kind 0): +0x00 the three vertices, +0x30 geometry, primitive, order byte. BLAS +0x3c: how
  // its vertices are packed, here not at all. A prebuilt structure's own nodes are in guest memory.
  // Two slots per lowered loop: [2 * seq] the candidate, [2 * seq + 1] the committed hit.
  static const char made[] =
    "inline bool g_rt_made(const device GpuRtInstMeta &im, uint at) {\n"
    "  return im.blas_prim_ptrs != 0ul && at < im.blas_total_tris && (((const device uint *)im.blas_prim_ptrs)[at] & 0x80000000u) != 0u;\n"
    "}\n";
  if (c->rtWords) textAdd(t, "%s%s", made, c->rtFew ? gpucRtHitFew : gpucRtHit);
  else textAdd(t, "%s",
    "struct RtSeen { ulong inst, tri; uint4 triw; const device GpuRtInstMeta *im; ulong rows; uint iid, at; };\n"
    "inline void g_rt_note(thread RtSeen &s, const device GpuRtTlasEntry *te, const device GpuRtInstMeta *ma, uint n, uint iid,\n"
    "    uint inst, uint tri, uint4 mw) {\n"
    "  s = RtSeen{};\n"
    "  if (te == nullptr || ma == nullptr || iid >= n) return;\n"
    "  const device GpuRtInstMeta &im = ma[iid];\n"
    "  s.inst = (te->guest_va + (ulong(inst >> 3) << 6) + 0x30ul) & 0xfffffffffful;\n"
    "  s.tri = ((ulong(im.blas_base_shr8) << 8) + (ulong(tri >> 3) << 6) + 0x30ul) & 0xfffffffffful;\n"
    "  s.triw = mw;\n"
    "  s.im = &im;\n"
    "  s.rows = te->pad;\n"
    "  s.iid = iid;\n"
    "  s.at = (tri >> 3) - 1u;\n"
    "}\n"
    "inline bool g_rt_made(const device GpuRtInstMeta &im, uint at) {\n"
    "  return im.blas_prim_ptrs != 0ul && at < im.blas_total_tris && (((const device uint *)im.blas_prim_ptrs)[at] & 0x80000000u) != 0u;\n"
    "}\n"
    "inline bool g_rt_word(ulong va, thread const RtSeen *s, uint n, thread uint &v, uint sees = ~0u) {\n"
    "  va &= 0xfffffffffcul;\n"
    "  for (uint i = 0u; i < n; i++) {\n"
    "    if (!(sees >> i & 1u) || s[i].inst == 0ul) continue;\n"
    "    ulong d = va - (s[i].inst - 0x30ul);\n"
    "    if (d < 0x80ul) {\n"
    "      uint k = uint(d) >> 2;\n"
    "      if (k >= 12u && k < 16u) { v = k == 12u ? s[i].im->word0 : k == 13u ? s[i].im->word1 : k == 14u ? 0u : s[i].im->blas_base_shr8; return true; }\n"
    "      if (k == 28u) { v = s[i].iid; return true; }\n"
    "      if (k < 12u && s[i].rows != 0ul) { v = ((const device uint *)s[i].rows)[12u * s[i].iid + k]; return true; }\n"
    "      return false;\n"
    "    }\n"
    "    d = va - (s[i].tri - 0x30ul);\n"
    "    if (d < 0x40ul) {\n"
    "      uint k = uint(d) >> 2;\n"
    "      if (k >= 12u) { v = s[i].triw[k & 3u]; return true; }\n"
    "      if (s[i].im->blas_geom_bases != 0ul && g_rt_made(*s[i].im, s[i].at)) {\n"
    "        v = k < 9u ? ((const device uint *)s[i].im->blas_geom_bases)[9u * s[i].at + k] : 0u; return true;   // no fourth vertex\n"
    "      }\n"
    "      return false;\n"
    "    }\n"
    "    if (va == (ulong(s[i].im->blas_base_shr8) << 8) + 0x3cul && g_rt_made(*s[i].im, s[i].at)) { v = 0x007f7f7fu; return true; }\n"
    "  }\n"
    "  return false;\n"
    "}\n"
    // Nearly every read of these shaders is none of a hit's words. Each of them would start in one of four 64 byte
    // units of an entry (instance node 128, triangle 64, the structure's head 64); all others are told by the units'
    // low 32 bits, without a look at memory. An empty entry or a wrong match goes to g_rt_word, which is exact.
    "inline bool g_rt_near(ulong va, thread const RtSeen *s, uint n, uint sees) {\n"
    "  uint u = uint(va >> 6); bool near = false;\n"
    "  for (uint i = 0u; i < n; i++) {\n"
    "    if (!(sees >> i & 1u)) continue;\n"
    "    uint tk = uint(s[i].tri >> 6);\n"
    "    near = near || u - uint(s[i].inst >> 6) < 2u || u == tk || u == tk - s[i].at - 1u;\n"
    "  }\n"
    "  return near;\n"
    "}\n"
    // n words, one after the other: all of them or none
    "inline bool g_rt_words(ulong va, thread const RtSeen *s, uint n, uint words, thread uint4 &v, uint sees = ~0u) {\n"
    "  v = uint4(0u);\n"
    "  if (!g_rt_near(va, s, n, sees)) return false;\n"
    "  for (uint k = 0u; k < words; k++) { uint w = 0u; if (!g_rt_word(va + 4ul * k, s, n, w, sees)) return false; v[k] = w; }\n"
    "  return true;\n"
    "}\n"
    // The words k and on (12 to 15 of either node, 28 the instance's index) of the hit in entry 0 or `keep`, if the address is exactly theirs. The answer is g_rt_words': that one takes the
    // first entry, in their order, with one of the words in its nodes, an instance's node before a triangle's. So `keep` may answer only when no entry before it that the read can meet has
    // any of these words (g_rt_clear), and a triangle's words only when they don't lie in the same entry's instance node.
    "inline bool g_rt_clear(ulong a, thread const RtSeen *s, uint keep, uint words, uint sees) {\n"
    "  bool clear = true; ulong z = a + 4ul * (words - 1u);\n"
    "  for (uint i = 0u; i < keep; i++) {\n"
    "    if (!(sees >> i & 1u)) continue;\n"
    "    ulong n = s[i].inst - 0x30ul, r = s[i].tri - 0x30ul, h = ((r - (ulong(s[i].at + 1u) << 6)) & 0xfffffffffful) + 0x3cul;\n"
    "    clear = clear && a - n >= 0x80ul && z - n >= 0x80ul && a - r >= 0x40ul && z - r >= 0x40ul && !(a <= h && h <= z);\n"
    "  }\n"
    "  return clear;\n"
    "}\n"
    "inline bool g_rt_hit(ulong va, thread const RtSeen *s, uint keep, uint sees, bool tri, uint k, uint words, thread uint4 &v) {\n"
    "  ulong a = va & 0xfffffffffcul;\n"
    "  for (uint j = 0u; j < 2u; j++) {\n"
    "    uint i = j == 0u ? 0u : keep;\n"
    "    if ((j != 0u && keep == 0u) || !(sees >> i & 1u) || s[i].inst == 0ul || (k == 16u ? a - s[i].tri >= 16ul : a != (tri ? s[i].tri : s[i].inst) + 4ul * (k - 12u))) continue;\n"
    "    if (tri && (a - (s[i].inst - 0x30ul) < 0x80ul || a + 4ul * (words - 1u) - (s[i].inst - 0x30ul) < 0x80ul)) continue;\n"
    "    if (j != 0u && !g_rt_clear(a, s, i, words, sees)) continue;\n"
    "    if (k == 16u) { uint q = uint(a >> 2) & 3u; v.x = q < 2u ? (q == 0u ? s[i].triw.x : s[i].triw.y) : q == 2u ? s[i].triw.z : s[i].triw.w; }\n"   // RT_ANY_WORD, one word
    "    else if (tri) { for (uint w = 0u; w < words; w++) v[w] = s[i].triw[(k + w) & 3u]; }\n"
    "    else if (k == 28u) v.x = s[i].iid;\n"
    "    else for (uint w = 0u; w < words; w++) { uint q = k + w; v[w] = q == 12u ? s[i].im->word0 : q == 13u ? s[i].im->word1 : q == 14u ? 0u : s[i].im->blas_base_shr8; }\n"
    "    return true;\n"
    "  }\n"
    "  return false;\n"
    "}\n"
    // one word the old way: a hit's if it is one, else the guest's
    "inline uint g_rt_read(ulong t, thread const RtSeen *s, uint n, uint sees, constant gpuEnv &env) {\n"
    "  uint4 v; if (g_rt_words(t, s, n, 1u, v, sees)) return v.x;\n"
    "  return *(device const uint *)g_host(t & ~3ul, WINDOW);\n"
    "}\n");
  textAdd(t, "%s",
    // The shader skips its trace when the header's root pointer (+0x30) is zero, which it is for every structure in
    // that mode. A structure the Metal table knows gets a non-zero root; no lowered loop follows it.
    "inline uint g_rt_root(ulong va, uint v, constant gpuEnv &env) {\n"
    "  if (v != 0u || (va & 0xfful) != 0x30ul) return v;\n"
    "  return g_rt_lookup(va, env) != nullptr ? 0x0du : 0u;\n"
    "}\n");
}

// The format helpers for the native ray text. A store of one channel (first selector X: 8, 16 or 32 bit) is written directly, whatever the other three selectors say: g_putD
// itself knows only the order XYZW, so nearly every such store of a ray shader went through the general g_put. Same bits as g_put: whole numbers are cut off at the format's
// largest value there too. Only this text and SHADER_FORM_TEXT have it, so every other shader keeps its text.
void rtQuickPut(C *c, Text *t) {
  static const char head[] = "FMT_WATTR void g_putD(uint format, uint sel, uint4 v, Buf b, constant gpuEnv &w) {\n";
  const char *at = strstr(gpucFormats, head);
  if (!at) { refuse(c, "rt-native: g_putD not found"); return; }
  at += sizeof head - 1u;
  textAdd(t, "%.*s%s%s", (int)(at - gpucFormats), gpucFormats,
          "  if (__builtin_expect((sel & 7u) == 4u, 1)) {\n"
          "    switch (format) {\n"
          "    case 5u: { G_WOOB(1u); ulong pa = g_host_put(b.at, w); if (pa) *(device uchar *)pa = uchar(min(v.x, 255u)); return; }\n"
          "    case 11u: { G_WOOB(2u); ulong pa = g_host_put(b.at & ~1ul, w); if (pa) *(device ushort *)pa = ushort(min(v.x, 65535u)); return; }\n"
          "    case 13u: { G_WOOB(2u); ulong pa = g_host_put(b.at & ~1ul, w); if (pa) *(device ushort *)pa = as_type<ushort>(half(as_type<float>(v.x))); return; }\n"
          "    case 20u: case 21u: case 22u: G_W4(v.x);\n"
          "    default: break;\n"
          "    }\n"
          "  }\n", at);
  if (!c->putDirect) return;
  // Plain Metal text (SHADER_FORM_TEXT): one function for all the stores. 0123c955 has seven: 0.0436 ms against 0.0457 with each one written out.
  const char *q = c->rtNative ? NULL : strstr(gpucPutQ, "inline void g_putQ(");
  if (q) textAdd(t, "%.*s__attribute__((noinline)) static %s", (int)(q - gpucPutQ), gpucPutQ, q + 7);
  else textAdd(t, "%s", gpucPutQ);
}

// A store whose format stands in a descriptor in memory. Each one carried a switch over some twenty formats and worked its address out twice (once for the check, once for the store).
// Now: p is the host address of b.at (0: outside the window, already reported, nothing is written). One channel of 8, 16 or 32 bits with X as first selector, nearly all there are, is
// written directly; every other format and selector goes to one shared function, the same g_putD as before, with few arguments: that call costs time even where it never runs (a403e76e 0.039 ms saved without it, 0.027 with this one, 0.022 with every argument on its own). Same bits as g_put for all formats, selectors and ranges: test_put_direct.
int rtPutDirect(const C *c) { return (c->rtNative || (c->p->stage == GPU_COMPUTE && (c->p->forms & SHADER_FORM_TEXT))) && !c->readthrough && !c->rawpages; }
const char gpucPutQ[] =
    "__attribute__((noinline)) static void g_putR(uint fs, uint4 v, ulong at, uint room, uint sf, constant gpuEnv &w) {\n"
    "  Buf b; b.at = at; b.room = room; b.step = sf & ~1u; b.first = sf & 1u; g_putD(fs & 127u, fs >> 7, v, b, w);\n"
    "}\n"
    "inline void g_putQ(uint format, uint sel, uint4 v, Buf b, ulong p, constant gpuEnv &w) {\n"
    "  if (p == 0ul) return;\n"
    "  uint n = (sel & 7u) != 4u ? 0u : format - 20u < 3u ? 4u : format == 11u || format == 13u ? 2u : format == 5u ? 1u : 0u;\n"
    "  if (__builtin_expect(n != 0u, 1)) {\n"
    "    if (!(b.first || n <= b.room)) return;\n"
    "    if (n == 4u) *(device uint *)(p & ~3ul) = v.x;\n"
    "    else if (n == 2u) *(device ushort *)(p & ~1ul) = format == 13u ? as_type<ushort>(half(as_type<float>(v.x))) : ushort(min(v.x, 65535u));\n"
    "    else *(device uchar *)p = uchar(min(v.x, 255u));\n"
    "    return;\n"
    "  }\n"
    "  g_putR(format | sel << 7, v, b.at, b.room, b.step | uint(b.first), w);\n"
    "}\n";
