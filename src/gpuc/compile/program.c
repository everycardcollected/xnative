// The instructions that can be reached, in blocks.
#include "gpuc.h"
int isSetpc(const Inst *i) { return i->row->enc == E_SOP1 && i->row->op == 32; } // s_setpc_b64
int isBranch(const Inst *i) { return (i->row->enc == E_SOPP && i->row->op >= 2 && i->row->op <= 9 && i->row->op != 3) || isSetpc(i); }
static int ends(const Inst *i) { return (i->row->enc == E_SOPP && (i->row->op == 1 || i->row->op == 2)) || isSetpc(i); } // s_endpgm, s_branch, s_setpc_b64
static int decodeScalarImm(const Inst *p, unsigned s, uint32_t *out) {
  if (s == 255) { *out = p->literal; return 1; }
  if (s >= 128 && s <= 192) { *out = s - 128; return 1; }
  if (s >= 193 && s <= 208) { *out = (uint32_t)(-(int32_t)(s - 192)); return 1; }
  return 0;
}
// Strictly resolve compiler far-jump sequence:
//   s_getpc_b64 s[n:n+1]
//   s_add_u32|s_sub_u32 s[n], s[n], imm_lo
//   s_addc_u32|s_subb_u32 s[n+1], s[n+1], imm_hi
//   s_setpc_b64 s[n:n+1]
// Only non-clobbering s_nop/s_waitcnt/s_clause may appear between instructions.
static int resolveFarJump(const Inst *hist, const uint32_t *hpc, int hn, const Inst *setpc, uint32_t nwords, uint32_t *out_to, uint32_t *out_getpc_at) {
  unsigned reg = instField(setpc, 0, 8);
  if (reg >= 105) return 0; // must be valid SGPR pair s[reg:reg+1]
  int state = 0; // 0: need addc/subb, 1: need add/sub, 2: need getpc
  int is_sub = 0;
  uint32_t imm_lo = 0, imm_hi = 0;
  uint32_t getpc_at = 0, getpc_next = 0;
  for (int k = hn - 1; k >= 0 && k >= hn - 6; k--) {
    const Inst *p = &hist[k];
    const char *nm = p->row->name;
    if (!strcmp(nm, "s_nop") || !strcmp(nm, "s_clause") || !strncmp(nm, "s_waitcnt", 9)) continue;
    if (state == 0) {
      int ac = !strcmp(nm, "s_addc_u32"), sb = !strcmp(nm, "s_subb_u32");
      if (!ac && !sb) return 0;
      unsigned d = instField(p, 16, 7), s0 = instField(p, 0, 8), s1 = instField(p, 8, 8);
      if (d != reg + 1) return 0;
      if (s0 == reg + 1 && decodeScalarImm(p, s1, &imm_hi)) {}
      else if (ac && s1 == reg + 1 && decodeScalarImm(p, s0, &imm_hi)) {}
      else return 0;
      is_sub = sb;
      state = 1;
    } else if (state == 1) {
      int ok_nm = is_sub ? !strcmp(nm, "s_sub_u32") : !strcmp(nm, "s_add_u32");
      if (!ok_nm) return 0;
      unsigned d = instField(p, 16, 7), s0 = instField(p, 0, 8), s1 = instField(p, 8, 8);
      if (d != reg) return 0;
      if (s0 == reg && decodeScalarImm(p, s1, &imm_lo)) {}
      else if (!is_sub && s1 == reg && decodeScalarImm(p, s0, &imm_lo)) {}
      else return 0;
      state = 2;
    } else if (state == 2) {
      if (strcmp(nm, "s_getpc_b64") != 0) return 0;
      unsigned d = instField(p, 16, 7);
      if (d != reg) return 0;
      getpc_at = hpc[k];
      getpc_next = hpc[k] + p->words;
      state = 3;
      break;
    }
  }
  if (state != 3) return 0;
  uint64_t uoff = ((uint64_t)imm_hi << 32) | (uint64_t)imm_lo;
  if ((uoff & 3ull) != 0ull) return 0;
  uint64_t base_bytes = (uint64_t)getpc_next * 4ull;
  uint64_t dst_bytes = is_sub ? (base_bytes - uoff) : (base_bytes + uoff);
  uint64_t lim_bytes = (uint64_t)nwords * 4ull;
  if (dst_bytes >= lim_bytes || (dst_bytes & 3ull) != 0ull) return 0;
  *out_to = (uint32_t)(dst_bytes / 4ull);
  *out_getpc_at = getpc_at;
  return 1;
}
static int isClassOp(unsigned op) { return op == 136u || op == 152u; }

static int classConstant(const Inst *i, unsigned src) {
  uint32_t bits;
  return inlineConstant(src, &bits) || src == R_NULL || (src == 255u && i->hasLiteral);
}

// Track an adjacent move so the scan can recognize a register mask without optimizing the shader.
static int classMovedMask(const Inst *prev, unsigned src) {
  if (!prev || prev->form != FORM_PLAIN) return 0;
  if (src >= 256u && prev->row->enc == E_VOP1 && prev->row->op == 1u && src - 256u == instField(prev, 17, 8))
    return classConstant(prev, instField(prev, 0, 9));
  return src < R_VCC && prev->row->enc == E_SOP1 && prev->row->op == 3u &&
         src == instField(prev, 16, 7) && classConstant(prev, instField(prev, 0, 8));
}

static void countClassTests(const gpuProgram *p, const uint8_t *mark, GpuClassTests *out) {
  Inst prev;
  uint32_t next = 0;
  for (uint32_t w = 0; w < p->words; w++) {
    if (!(mark[w] & 1u)) continue;
    Inst i;
    instDecode(p->code + w, p->words - w, &i);
    const unsigned enc = i.row->enc;
    if ((enc == E_VOPC || enc == E_VOP3) && isClassOp(i.row->op)) {
      unsigned src = 256u + instField(&i, 9, 8);
      int plain = 1;
      if (enc == E_VOP3) {
        src = instField(&i, 41, 9);
        plain = !instField(&i, 9, 1) && !instField(&i, 62, 1);
      } else if (i.form == FORM_SDWA) {
        if (i.word[1] >> 31) src -= 256u;
        plain = (i.word[1] >> 24 & 63u) == 6u;
      }
      const Inst *move = w && next == w && !(mark[w] & 2u) ? &prev : NULL;
      const int constant = classConstant(&i, src) || classMovedMask(move, src);
      out->tests++;
      out->constant += constant;
      out->eligible += constant && plain;
    }
    prev = i;
    next = w + i.words;
  }
}

static void programReadOrScan(C *c, GpuClassTests *tests) {
  const gpuProgram *p = c->p;
  uint32_t n = p->words, top = 0;
  uint8_t *mark = calloc(n + 1, 1); // 1 read, 2 starts a block, 4 far-jump s_getpc_b64
  uint32_t *todo = malloc((n + 1) * 4);
  uint32_t *farTo = calloc(n + 1, 4);
  uint32_t *farGpc = calloc(n + 1, 4); // farGpc[setpc_w] = getpc_w + 1
  if (!mark || !todo || !farTo || !farGpc) {
    free(mark), free(todo), free(farTo), free(farGpc);
    refuse(c, "out of memory reading the program");
  }
  Inst i;
  todo[top++] = 0, mark[0] = 2;
  Op fail = {0};
  while (top) {
    uint32_t w = todo[--top];
    Inst hist[8]; uint32_t hpc[8]; int hn = 0;
    while (!(mark[w] & 1)) {
      if (mark[w] & 2) hn = 0; // block leader reached by fallthrough resets far-jump history
      if (w >= n || !instDecode(p->code + w, n - w, &i)) {
        fail.at = w, c->now = 0;
        free(mark), free(todo), free(farTo), free(farGpc);
        refuse(c, "0x%04x no instruction", w * 4);
      }
      mark[w] |= 1;
      uint32_t next = w + i.words;
      if (isSetpc(&i)) {
        uint32_t to = 0, gpc = 0;
        if (!resolveFarJump(hist, hpc, hn, &i, n, &to, &gpc)) {
          free(mark), free(todo), free(farTo), free(farGpc);
          refuse(c, "0x%04x s_setpc_b64: not supported", w * 4);
        }
        farTo[w] = to;
        farGpc[w] = gpc + 1u;
        mark[gpc] |= 4;
        if (!(mark[to] & 1)) todo[top++] = to;
        mark[to] |= 2;
        break;
      }
      if (isBranch(&i)) {
        int64_t to = (int64_t)next + (int16_t)(i.bits & 0xffff);
        if (to < 0 || to >= n) { free(mark), free(todo), free(farTo), free(farGpc); refuse(c, "0x%04x a branch out of the program", w * 4); }
        if (!mark[to]) todo[top++] = (uint32_t)to;
        mark[to] |= 2;
        if (!ends(&i)) mark[next < n ? next : n] |= 2;
        hn = 0;
      } else {
        if (hn < 8) { hist[hn] = i; hpc[hn] = w; hn++; }
        else { memmove(hist, hist + 1, 7 * sizeof(Inst)); memmove(hpc, hpc + 1, 7 * sizeof(uint32_t)); hist[7] = i; hpc[7] = w; }
      }
      if (ends(&i)) break;
      w = next;
    }
  }
  // Post-discovery check: refuse if any interior instruction of a far-jump sequence became a block leader.
  for (uint32_t w = 0; w < n; w++) {
    if (!farGpc[w]) continue;
    uint32_t gpc = farGpc[w] - 1u;
    for (uint32_t k = gpc + 1u; k <= w; k++) {
      if ((mark[k] & 1) && (mark[k] & 2)) {
        free(mark), free(todo), free(farTo), free(farGpc);
        refuse(c, "0x%04x s_setpc_b64: interior block leader at 0x%04x", w * 4, k * 4);
      }
    }
  }
  free(farGpc);
  if (tests) {
    countClassTests(p, mark, tests);
    free(mark), free(todo), free(farTo);
    return;
  }
  int *opAt = malloc((n + 1) * sizeof(int)), *blockAt = malloc((n + 1) * sizeof(int));
  c->op = calloc(n + 1, sizeof(Op));
  for (uint32_t w = 0; w < n; w++)
    if (mark[w] & 1) {
      if (mark[w] & 2) c->nblock++;
      opAt[w] = (int)c->nop;
      Op *o = &c->op[c->nop++];
      o->at = w, o->farGetpc = (mark[w] & 4) ? 1 : 0, instDecode(p->code + w, n - w, &o->i);
    }
  c->block = calloc(c->nblock, sizeof(Block));
  int b = -1;
  for (uint32_t k = 0; k < c->nop; k++) {
    uint32_t w = c->op[k].at;
    if (mark[w] & 2) c->block[++b] = (Block){.at = w, .first = k, .mode = -1, .exitMode = -1}, blockAt[w] = b;
    c->block[b].count++;
  }
  for (b = 0; b < c->nblock; b++) {
    Block *x = &c->block[b];
    Op *last = &c->op[x->first + x->count - 1];
    uint32_t next = last->at + last->i.words;
    if (isSetpc(&last->i)) x->next[x->nnext++] = blockAt[farTo[last->at]];
    else if (isBranch(&last->i)) x->next[x->nnext++] = blockAt[next + (int16_t)(last->i.bits & 0xffff)];
    if (!ends(&last->i)) x->next[x->nnext++] = blockAt[next];
    if (x->nnext == 2 && x->next[0] == x->next[1]) x->nnext = 1;
  }
  for (b = 0; b < c->nblock; b++)
    for (int k = 0; k < c->block[b].nnext; k++) {
      Block *t = &c->block[c->block[b].next[k]];
      t->prev = realloc(t->prev, (t->nprev + 1) * sizeof(int));
      t->prev[t->nprev++] = b;
    }
  free(mark), free(todo), free(farTo), free(opAt), free(blockAt);
}

void programRead(C *c) { programReadOrScan(c, NULL); }

gpuErr gpuClassTests(const gpuProgram *p, GpuClassTests *out, char why[160]) {
  *out = (GpuClassTests){0};
  why[0] = 0;
  if (p->stage != GPU_PIXEL) return GPU_OK;
  uint32_t w = 0;
  // A word that looks like a class opcode only asks for the instruction scan.
  for (; w < p->words; w++) {
    const uint32_t code = p->code[w];
    if ((code >> 25 == 0x3eu && isClassOp(code >> 17 & 255u)) ||
        (code >> 26 == 0x35u && isClassOp(code >> 16 & 1023u))) break;
  }
  if (w == p->words) return GPU_OK;
  C *c = calloc(1, sizeof *c);
  if (!c) { snprintf(why, 160, "out of memory"); return GPU_REFUSED; }
  c->p = p;
  if (setjmp(c->fail)) {
    snprintf(why, 160, "%s", c->why);
    free(c);
    return GPU_REFUSED;
  }
  programReadOrScan(c, out);
  free(c);
  return GPU_OK;
}
