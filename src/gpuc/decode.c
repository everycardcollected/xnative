// The decoder: gfx1013. Encodings from AMD's RDNA ISA documents, instructions and operand codes from the machine-readable ISA (isa/gen.py).
// Every pattern the tables do not give is refused: an opcode, an operand code its field may not hold, a bit no field has.
//
// OPENING [D], the one place: gfx1013 is read as RDNA 1's set with RDNA 2's two ray instructions. So VOP2 6, VOP3 262 and VOP3 320 are MAC_LEGACY /
// MAD_LEGACY (the product rounded, then the sum) where RDNA 2 has FMAC_LEGACY / FMA_LEGACY there (fused). It follows from the family (V_MAD_F32, which
// only RDNA 1 has, is in the programs) and is not proven. To change it: which file isa/gen.py reads.
#include "decode.h"
#include <string.h>

static int in(unsigned set, uint32_t code) { return code < 512 && (isaSets[set][code >> 5] >> (code & 31) & 1); }
static const IsaRow *find(unsigned enc, uint32_t op) {
  int lo = 0, hi = (int)(sizeof isaRows / sizeof *isaRows) - 1;
  while (lo <= hi) {
    int m = (lo + hi) / 2;
    const IsaRow *r = &isaRows[m];
    if (r->enc == enc && r->op == op) return r;
    if (r->enc < enc || (r->enc == enc && r->op < op)) lo = m + 1; else hi = m - 1;
  }
  return 0;
}
// the encoding and the opcode of the first word; `two`: the encoding has two words
static int encoding(uint32_t w, uint32_t w1, int have1, unsigned *enc, uint32_t *op, int *two) {
  *two = 0;
  if (!(w >> 31)) {
    if (w >> 25 == 0x3f) return *enc = E_VOP1, *op = w >> 9 & 255, 1;
    if (w >> 25 == 0x3e) return *enc = E_VOPC, *op = w >> 17 & 255, 1;
    return *enc = E_VOP2, *op = w >> 25 & 63, 1;
  }
  if (w >> 30 == 2) {
    if (w >> 23 == 0x17d) return *enc = E_SOP1, *op = w >> 8 & 255, 1;
    if (w >> 23 == 0x17e) return *enc = E_SOPC, *op = w >> 16 & 127, 1;
    if (w >> 23 == 0x17f) return *enc = E_SOPP, *op = w >> 16 & 127, 1;
    if (w >> 28 == 11) return *enc = E_SOPK, *op = w >> 23 & 31, 1;
    return *enc = E_SOP2, *op = w >> 23 & 127, 1;
  }
  if (w >> 26 == 0x32) return *enc = E_VINTRP, *op = w >> 16 & 3, 1;
  if (!have1) return 0;
  *two = 1;
  switch (w >> 26) {
  case 0x33: return *enc = E_VOP3P, *op = w >> 16 & 127, 1;
  case 0x35: return *enc = E_VOP3, *op = w >> 16 & 1023, 1;
  case 0x36: return *enc = E_DS, *op = w >> 18 & 255, 1;
  case 0x37: return *enc = (w >> 14 & 3) == 0 ? E_FLAT : (w >> 14 & 3) == 1 ? E_FLAT_SCRATCH : E_FLAT_GLBL, *op = w >> 18 & 127, (w >> 14 & 3) != 3;
  case 0x38: return *enc = E_MUBUF, *op = (w >> 18 & 127) | (w >> 25 & 1) << 7, 1;
  case 0x3a: return *enc = E_MTBUF, *op = (w >> 16 & 7) | (w1 >> 21 & 1) << 3, 1;
  case 0x3c: return *enc = E_MIMG, *op = (w >> 18 & 127) | (w & 1) << 7, 1;
  case 0x3d: return *enc = E_SMEM, *op = w >> 18 & 255, 1;
  case 0x3e: return *enc = E_EXP, *op = 0, 1;
  }
  return 0;
}
// SDWA's word: what each half of an operand is read from. `second`: the instruction has a second vector source
static int sdwaOk(const IsaRow *r, uint32_t d, int second, int compare) {
  if (d >> 22 & 1 || d >> 30 & 1) return 0;                               // bits no field has
  if ((d >> 16 & 7) == 7 || (second && (d >> 24 & 7) == 7)) return 0;     // a selection past the whole word
  if (compare || r->flags & F_SDWA_SDST) { if (d >> 15 & 1 && !in(S_OPR_SREG, d >> 8 & 127)) return 0; }
  else if ((d >> 8 & 7) == 7 || (d >> 11 & 3) == 3) return 0;
  if (d >> 23 & 1 && !in(S_OPR_SRC_SIMPLE, d & 255)) return 0;           // a scalar source
  return 1;
}
static int dppOk(uint32_t c) { // the 9 bits of dpp_ctrl: RDNA ISA, "DPP16"
  return c < 0x100 || (c > 0x100 && c < 0x110) || (c > 0x110 && c < 0x120) || (c > 0x120 && c < 0x130) || c == 0x140 || c == 0x141 || (c >= 0x150 && c < 0x170);
}
int instDecode(const uint32_t *code, uint32_t words, Inst *o) {
  unsigned enc; uint32_t op; int two;
  if (!words || !encoding(code[0], words > 1 ? code[1] : 0, words > 1, &enc, &op, &two)) return 0;
  const IsaRow *r = find(enc, op);
  if (!r) return 0;
  uint32_t n = two ? 2 : 1;
  uint64_t bits = code[0] | (two ? (uint64_t)code[1] << 32 : 0);
  if (bits & isaReserved[enc]) return 0;
  *o = (Inst){.row = r, .bits = bits, .word = code};
  int vector = enc == E_VOP1 || enc == E_VOP2 || enc == E_VOPC, wants = 0;
  uint32_t src0 = code[0] & 511;
  if (vector && r->fields && (src0 == 249 || src0 == 250 || src0 == 233 || src0 == 234)) {
    uint32_t d;
    o->form = src0 == 249 ? FORM_SDWA : src0 == 250 ? FORM_DPP16 : FORM_DPP8;
    if (!(r->flags & (src0 == 249 ? F_SDWA : src0 == 250 ? F_DPP16 : F_DPP8)) || words < 2) return 0;
    d = code[1];
    if (o->form == FORM_SDWA && !sdwaOk(r, d, enc != E_VOP1, enc == E_VOPC)) return 0;
    if (o->form == FORM_DPP16 && (!dppOk(d >> 8 & 511) || d >> 17 & 1)) return 0;
    n++;
  }
  for (unsigned k = 0; k < r->fields; k++) {
    const IsaField *f = &r->field[k];
    uint32_t v = (uint32_t)(bits >> f->at) & ((1u << f->width) - 1);
    if (vector && f->at == 0 && o->form) continue; // the marker
    if (o->form == FORM_SDWA && f->width == 8 && f->at == 9) { if (code[1] >> 31 && !in(S_OPR_SRC_SIMPLE, v)) return 0; continue; }
    if (v == 255 && f->width >= 8 && f->set != S_OPR_VGPR && in(f->set, 255)) { wants = 1; continue; }
    if (!in(f->set, v * f->scale)) return 0;
  }
  if (enc == E_VOP3 && op == 384) // [M] by the tester over the title's programs: V_NOP's unused source takes a constant like a used one
    wants |= (bits >> 32 & 511) == 255 || (bits >> 41 & 511) == 255 || (bits >> 50 & 511) == 255;
  int none = vector && !r->fields; // no operand: the source's bits choose nothing, but a constant's code still brings the constant
  if (none && (src0 == 249 || src0 == 250 || src0 == 233 || src0 == 234)) return 0; // [U] what these do to an instruction without operands
  wants |= none && src0 == 255;
  if (wants && !(r->flags & (F_LITERAL | F_ALWAYS)) && !(enc == E_VOP3 && op == 384) && !none) return 0;
  if (wants || r->flags & F_ALWAYS) {
    if (words <= n) return 0;
    o->hasLiteral = 1, o->literal = code[n++];
  }
  if (enc == E_MIMG) n += code[0] >> 1 & 3;
  if (n > words) return 0;
  o->words = n;
  return 1;
}
// whether an instruction of the long form has a short form too: the names say which is meant
static int hasShort(const IsaRow *r) {
  for (unsigned k = 0; k < sizeof isaRows / sizeof *isaRows; k++)
    if ((isaRows[k].enc == E_VOP1 || isaRows[k].enc == E_VOP2 || isaRows[k].enc == E_VOPC || isaRows[k].enc == E_VINTRP) && !strcmp(isaRows[k].name, r->name)) return 1;
  return 0;
}
static int hasLong(const IsaRow *r) {
  for (unsigned k = 0; k < sizeof isaRows / sizeof *isaRows; k++)
    if (isaRows[k].enc == E_VOP3 && !strcmp(isaRows[k].name, r->name)) return 1;
  return 0;
}
uint32_t gpuDecode(const uint32_t *code, uint32_t words, char name[48]) {
  Inst i;
  if (!instDecode(code, words, &i)) return 0;
  const IsaRow *r = i.row;
  const char *s = "";
  if (!r->fields || !strcmp(r->name, "v_readfirstlane_b32")) s = r->enc == E_VOP3 ? "_e64" : r->enc == E_VINTRP ? "_e32" : ""; // as LLVM names them
  else if (r->enc == E_VOP1 || r->enc == E_VOP2 || r->enc == E_VOPC) s = i.form == FORM_SDWA ? "_sdwa" : i.form ? "_dpp" : hasLong(r) ? "_e32" : "";
  else if (r->enc == E_VOP3 && hasShort(r)) s = "_e64";
  strcpy(name, r->name);
  strcat(name, s);
  return i.words;
}
