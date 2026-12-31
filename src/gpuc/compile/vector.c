// Vector arithmetic: one row of a table per operation, one reader of operands for all encodings and forms (VOP1 VOP2 VOP3 VOPC VOP3P, SDWA, DPP).
#include "gpuc.h"
// types, result first: u i bits, b bits that take neg and abs, f float, h half (low or chosen 16 bits), w s 16-bit integers, U L 64 bits, m a mask.
// x: the instruction writes its result over part of d, the old value, itself.
typedef struct { const char *name, *type, *expr; } Row;
static const Row rows[] = {
#include "vector.inc"
};
static const uint16_t halfConstants[] = {0x3800, 0xb800, 0x3c00, 0xbc00, 0x4000, 0xc000, 0x4400, 0xc400, 0x3118};
typedef struct { const char *text; int neg, abs, sel, sext; unsigned code; } Operand;
typedef struct {
  const Row *r;
  unsigned dst, clamp, omod, opsel; int compare, n;
  Operand s[4];
  int dstSel, dstUnused; unsigned sdst;
  const char *valid; // DPP: whether the lane takes part
} V;
static const char *cname(char t) { return t == 'f' ? "float" : t == 'h' ? "half" : t == 'i' ? "int" : t == 'w' ? "ushort" : t == 's' ? "short" : (t == 'U' || t == 'D') ? "ulong" : t == 'L' ? "long" : t == 'm' ? "bool" : "uint"; }
static int is16(char t) { return t == 'h' || t == 'w' || t == 's'; }
// an operand's value in its type, modifiers applied
static const char *value(C *c, const V *v, int k, char t) {
  const Operand *o = &v->s[k];
  const char *x = o->text;
  if (t == 'm') return x;
  if (t == 'D') {
    if (o->sel != 6) refuse(c, "SDWA selector of an f64 operand");
    if (o->abs) x = tmp(c, "(%s & 0x7ffffffffffffffful)", x);
    if (o->neg) x = tmp(c, "(%s ^ 0x8000000000000000ul)", x);
    return x;
  }
  if (t == 'U' || t == 'L') { if (o->neg || o->abs || o->sel != 6) refuse(c, "modifiers of a 64-bit operand"); return tmp(c, "as_type<%s>(%s)", cname(t), x); }
  if (is16(t)) {
    if (o->code >= 240 && o->code <= 248 && t != 'h') refuse(c, "a float constant of 16 bits");
    if (o->code >= 240 && o->code <= 248) x = tmp(c, "0x%xu", halfConstants[o->code - 240]);
    if (o->sel == 5) x = tmp(c, "(%s >> 16)", x);
    else if (o->sel < 4) x = tmp(c, o->sext ? "uint(int(%s << %d) >> 24)" : "(%s >> %d & 0xffu)", x, o->sext ? 24 - 8 * o->sel : 8 * o->sel);
    x = tmp(c, "ushort(%s)", x);
    if (o->abs) x = tmp(c, "ushort(%s & 0x7fff)", x);
    if (o->neg) x = tmp(c, "ushort(%s ^ 0x8000)", x);
    if ((o->neg || o->abs) && t != 'h') refuse(c, "float modifiers of an integer");
    return tmp(c, "as_type<%s>(%s)", cname(t), x);
  }
  if (o->sel < 4) x = tmp(c, o->sext ? "uint(int(%s << %d) >> 24)" : "(%s >> %d & 0xffu)", x, o->sext ? 24 - 8 * o->sel : 8 * o->sel);
  else if (o->sel == 4) x = tmp(c, o->sext ? "uint(int(%s << 16) >> 16)" : "(%s & 0xffffu)", x);
  else if (o->sel == 5) x = tmp(c, o->sext ? "uint(int(%s) >> 16)" : "(%s >> 16)", x);
  if ((o->neg || o->abs) && t != 'f' && t != 'b') refuse(c, "float modifiers of an integer");
  if (t == 'f' && !(c->mode & 0x30) && (o->code == 255 || o->code < 240)) { // Apple's compiler does not flush a constant
    uint32_t w;
    if (srcConst(c, o->code, &w) && !(w & 0x7f800000) && w & 0x7fffff && o->sel == 6) x = w >> 31 ? "0x80000000u" : "0u";
  }
  if (o->abs) x = tmp(c, "(%s & 0x7fffffffu)", x);
  if (o->neg) x = tmp(c, "(%s ^ 0x80000000u)", x);
  return t == 'u' || t == 'b' ? x : tmp(c, "as_type<%s>(%s)", cname(t), x);
}
static const char *operand(C *c, unsigned code, char t) {
  if (t == 'm') return srcM(c, code);
  if (t == 'D') return src64f(c, code);
  if (t == 'U' || t == 'L') return src64(c, code);
  return src(c, code);
}
// DPP: source 0 comes from another lane
static void dpp(C *c, V *v, unsigned vgpr, uint32_t w, int eight) {
  int id = ++c->label, fi, bc = 0;
  const char *l, *in = "true", *enabled = 0, *e = execMask(c), *x = vop(c, vgpr);
  if (eight) {
    fi = (F_(0, 9) & 1) == 0; // 233: no, 234: yes
    l = tmp(c, "((LANE & ~7u) | ((0x%xu >> ((LANE & 7u) * 3u)) & 7u))", w >> 8);
  } else {
    unsigned k = w >> 8 & 511, n = k & 15;
    fi = w >> 18 & 1, bc = w >> 19 & 1;
    if (w >> 24 != 0xff) {
      if (v->sdst || v->compare) refuse(c, "DPP lane masks with a predicate result");
      enabled = tmp(c, "((0x%xu >> (LANE >> 4)) & (0x%xu >> ((LANE >> 2) & 3u)) & 1u)", w >> 28, w >> 24 & 15);
    }
    if (k < 0x100) l = tmp(c, "((LANE & ~3u) | ((0x%xu >> ((LANE & 3u) * 2u)) & 3u))", k);
    else if (k < 0x110) l = tmp(c, "(LANE + %uu)", n), in = tmp(c, "(LANE & 15u) + %uu < 16u", n);
    else if (k < 0x120) l = tmp(c, "(LANE - %uu)", n), in = tmp(c, "(LANE & 15u) >= %uu", n);
    else if (k < 0x130) l = tmp(c, "((LANE & ~15u) | ((LANE - %uu) & 15u))", n);
    else if (k == 0x140) l = "(LANE ^ 15u)";
    else if (k == 0x141) l = "(LANE ^ 7u)";
    else if (k >= 0x150 && k < 0x160) l = tmp(c, "((LANE & ~15u) | %uu)", n);
    else if (k < 0x170) l = tmp(c, "((LANE & ~15u) | ((LANE & 15u) ^ %uu))", n);
    else refuse(c, "DPP control 0x%x", k);
  }
  c->crossLane = 1;
  if (c->lossy && (c->p->stage == GPU_VERTEX || eight || (w >> 8 & 511) >= 0x100)) { // only within a pixel quad unless fragment uses full simdgroup
    int wide_dpp = (c->p->stage == GPU_VERTEX) || !eight;
    for (unsigned k = 0; !wide_dpp && eight && k < 8; k++) if ((w >> (8 + 3 * k) & 7) >> 2 != k >> 2) wide_dpp = 1;
    if (wide_dpp) {
      if (c->p->stage == GPU_PIXEL) c->pixelSimd = 1;
      else refuse(c, "across a wave whose lanes are not all there");
    }
  }
  if (c->dual) {
    emit(c, "uint t%d_[2]; bool t%dc_[2];", id, id);
    if (fi) emitDual(c, "t%d_[h_] = LANES(%s, ushort(%s & 31u)); t%dc_[h_] = %s;", id, x, l, id, in);
    else emitDual(c, "t%d_[h_] = LANES(%s, ushort(%s & 31u)); t%dc_[h_] = LANES(ushort(%s), ushort(%s & 31u)) != 0 && (%s);", id, x, l, id, e, l, in);
    bc |= eight; // a lane EXEC has not reads as 0
    v->s[0].text = bc ? tmp(c, "(t%dc_[h_] ? t%d_[h_] : 0u)", id, id) : tmp(c, "t%d_[h_]", id);
    v->valid = bc ? enabled : enabled ? tmp(c, "%s && t%dc_[h_]", enabled, id) : tmp(c, "t%dc_[h_]", id);
    return;
  }
  if (fi) {
    emit(c, "uint t%d_ = LANES(%s, ushort(%s & 31u)); bool t%dc_ = %s;", id, x, l, id, in);
  } else {
    emit(c, "uint t%d_ = LANES(%s, ushort(%s & 31u)); bool t%dc_ = LANES(ushort(%s), ushort(%s & 31u)) != 0 && (%s);", id, x, l, id, e, l, in);
  }
  bc |= eight; // a lane EXEC has not reads as 0
  v->s[0].text = bc ? tmp(c, "(t%dc_ ? t%d_ : 0u)", id, id) : tmp(c, "t%d_", id);
  v->valid = bc ? enabled : enabled ? tmp(c, "%s && t%dc_", enabled, id) : tmp(c, "t%dc_", id);
}
static void read(C *c, V *v) {
  const Inst *i = &c->now->i;
  int e = i->row->enc;
  const char *t = v->r ? v->r->type : 0;
  unsigned code[4] = {0};
  for (int k = 0; k < 4; k++) v->s[k].sel = 6;
  if (e == E_VOP3) {
    v->dst = F_(0, 8), v->clamp = F_(15, 1), v->omod = F_(59, 2);
    code[0] = instField(i, 32, 9), code[1] = instField(i, 41, 9), code[2] = instField(i, 50, 9);
    int b = v->sdst == 1; // VOP3B: a mask result where abs and opsel are
    v->sdst = b ? F_(8, 7) : 0;
    for (int k = 0; k < 3; k++) v->s[k].neg = F_(61, 3) >> k & 1, v->s[k].abs = b ? 0 : F_(8, 3) >> k & 1;
    v->opsel = b ? 0 : F_(11, 4);
  } else {
    v->dst = F_(17, 8), code[0] = F_(0, 9), code[1] = 256 + F_(9, 8), code[2] = R_VCC; // a third source of the short form is VCC or the constant
    if (v->sdst == 1) v->sdst = R_VCC;
    if (i->form == FORM_SDWA) {
      uint32_t w = i->word[1];
      code[0] = (w & 255) | (w >> 23 & 1 ? 0 : 256);
      if (w >> 31) code[1] &= 255;
      v->s[0].sel = w >> 16 & 7, v->s[0].sext = w >> 19 & 1, v->s[0].neg = w >> 20 & 1, v->s[0].abs = w >> 21 & 1;
      v->s[1].sel = w >> 24 & 7, v->s[1].sext = w >> 27 & 1, v->s[1].neg = w >> 28 & 1, v->s[1].abs = w >> 29 & 1;
      if (e == E_VOPC) { if (w >> 15 & 1) v->sdst = w >> 8 & 127, v->compare |= 2; }
      else v->dstSel = w >> 8 & 7, v->dstUnused = w >> 11 & 3, v->clamp = w >> 13 & 1, v->omod = w >> 14 & 3;
    } else if (i->form == FORM_DPP16) {
      uint32_t w = i->word[1];
      v->s[0].neg = w >> 20 & 1, v->s[0].abs = w >> 21 & 1, v->s[1].neg = w >> 22 & 1, v->s[1].abs = w >> 23 & 1;
    }
  }
  if (!t) return;
  for (int k = 0; k < v->n; k++) {
    Operand *o = &v->s[k];
    char ty = t[1 + k];
    if (k == 0 && (i->form == FORM_DPP8 || i->form == FORM_DPP16)) { o->code = 256; dpp(c, v, i->word[1] & 255, i->word[1], i->form == FORM_DPP8); continue; }
    o->code = code[k], o->text = operand(c, code[k], ty);
    if (is16(ty) && e == E_VOP3 && v->opsel >> k & 1) o->sel = 5;
  }
}
static int vIdChar(char ch) {
  return ch == '_' || (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9');
}
static const char *vWrapAtom(C *c, const char *s) {
  int depth = 0, need = 0;
  for (const char *p = s; *p; p++) {
    if (*p == '(' || *p == '[') depth++;
    else if (*p == ')' || *p == ']') depth--;
    else if (depth == 0 && !vIdChar(*p) && *p != '<' && *p != '>') { need = 1; break; }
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
static void write(C *c, const V *v, char t, const char *r) {
  const char *d = vop(c, v->dst);
  const char *on = v->valid ? tmp(c, "if (%s) ", v->valid) : "";
  if (t == 'U' || t == 'L' || t == 'D') { const char *d1 = vop(c, v->dst + 1); emitLane(c, "%s{ %s = uint(%s); %s = uint(as_type<ulong>(%s) >> 32); }", on, d, r, d1, r); return; }
  const char *bits = t == 'f' ? tmp(c, "as_type<uint>(%s)", r) : t == 'i' ? tmp(c, "uint(%s)", r) : is16(t) ? tmp(c, "uint(as_type<ushort>(%s))", r) : r;
  if (c->now->i.form == FORM_SDWA && v->dstSel != 6) {
    int lo = v->dstSel < 4 ? 8 * v->dstSel : v->dstSel == 5 ? 16 : 0, w = v->dstSel < 4 ? 8 : 16;
    uint32_t m = (w == 8 ? 0xffu : 0xffffu) << lo;
    if (v->dstUnused == 1) refuse(c, "SDWA sign extension of the result");
    const char *ba = vWrapAtom(c, bits);
    bits = v->dstUnused == 2 ? tmp(c, "((%s & 0x%xu) | (%s << %d & 0x%xu))", d, ~m, ba, lo, m) : tmp(c, "(%s << %d & 0x%xu)", ba, lo, m);
  } else if (is16(t) && c->now->i.form != FORM_SDWA) {
    const char *ba = vWrapAtom(c, bits);
    bits = v->opsel & 8 ? tmp(c, "((%s & 0xffffu) | %s << 16)", d, ba) : tmp(c, "((%s & 0xffff0000u) | %s)", d, ba);
  }
  emitLane(c, "%s%s = %s;", on, d, bits);
}
// what the result passes through: output modifier, then the clamp
static const char *finish(C *c, const V *v, char t, const char *r) {
  if (v->omod) { // with f16 denormals on, the ISA ignores it
    if (t != 'f' && t != 'h') refuse(c, "an output modifier");
    if (t == 'f') r = tmp(c, "g_omod(%s, %s)", r, v->omod == 1 ? "2.0f" : v->omod == 2 ? "4.0f" : "0.5f");
  }
  if (v->clamp) {
    if (t == 'f' || t == 'h') r = tmp(c, "g_sat(%s)", r);
    else refuse(c, "clamp of an integer result");
  }
  return r;
}
static const Row *find(const char *n) {
  for (unsigned k = 0; k < sizeof rows / sizeof *rows; k++) if (!strcmp(rows[k].name, n)) return &rows[k];
  return 0;
}
static void openTemps(C *c, const V *v, const char *type, int id, int skip) {
  (void)skip;
  for (int k = 0; k < v->n; k++) emitLane(c, "%s %c%d = %s;", cname(type[1 + k]), "abce"[k], id, value(c, v, k, type[1 + k]));
}
static char *rename_(C *c, const char *e, int id) { // the row's a b c d, made unique
  char *o = tmp(c, "%*s", (int)strlen(e) * 8 + 8, ""), *q = o;
  for (const char *p = e; *p; p++) {
    int word = p > e && (p[-1] == '_' || (p[-1] >= 'a' && p[-1] <= 'z') || (p[-1] >= 'A' && p[-1] <= 'Z') || (p[-1] >= '0' && p[-1] <= '9'));
    int next = (p[1] >= 'a' && p[1] <= 'z') || (p[1] >= '0' && p[1] <= '9') || p[1] == '_' || p[1] == '(';
    if (*p >= 'a' && *p <= 'd' && !word && !next) q += sprintf(q, "%c%d", *p, id); else *q++ = *p;
  }
  *q = 0;
  return o;
}
static int opConstRaw(unsigned k, uint32_t lit, const uint32_t sconst[R_COUNT], const uint8_t sconstOk[R_COUNT], uint32_t *w) {
  static const uint32_t f[9] = {0x3f000000, 0xbf000000, 0x3f800000, 0xbf800000, 0x40000000, 0xc0000000, 0x40800000, 0xc0800000, 0x3e22f983};
  if (k >= 128 && k <= 192) { *w = k - 128; return 1; }
  if (k >= 193 && k <= 208) { *w = 192 - k; return 1; }
  if (k >= 240 && k <= 248) { *w = f[k - 240]; return 1; }
  if (k == 255) { *w = lit; return 1; }
  if (k == R_NULL) { *w = 0; return 1; }
  if (k < R_SCC && sconstOk && sconstOk[k] == 1u) { *w = sconst[k]; return 1; }
  return 0;
}
static int vConstVal(C *c, const Operand *o, uint32_t *w) {
  if (o->sel != 6 || o->neg || o->abs) return 0;
  return opConstRaw(o->code, c->now->i.literal, c->sconst, c->sconstOk, w);
}
// Sound float-class query for an operand:
//   eb <= 127: proven finite with |x| <= 2^eb; eb == 128: proven finite; eb == 255: unknown.
//   fl bitflags (only non-zero when eb <= 128): VF_NZ (x != 0 after FTZ), VF_NN (x >= 0), VF_POSN (x >= 2^-60).
static void vFloatClassCore(int mode, uint32_t lit, const uint32_t sconst[R_COUNT], const uint8_t sconstOk[R_COUNT],
                            const uint8_t vfb[256], const uint8_t vfl[256], const Operand *o, int is_dpp_src0,
                            uint8_t *eb, uint8_t *fl) {
  *eb = 255; *fl = 0;
  if (is_dpp_src0 || o->sel != 6) return;
  int keep_denorm = (mode >= 0 && !((unsigned)mode >> 8 & 0x30) && (mode & 0x30));
  uint32_t w = 0;
  if (opConstRaw(o->code, lit, sconst, sconstOk, &w)) {
    if (o->abs) w &= 0x7fffffffu;
    if (o->neg) w ^= 0x80000000u;
    uint32_t mag = w & 0x7fffffffu;
    uint32_t exp = mag & 0x7f800000u;
    if (exp == 0x7f800000u) return; // Inf or NaN
    if (mag == 0u || (exp == 0u && !keep_denorm)) { *eb = 0; *fl = VF_NN; return; } // zero or flushed subnormal
    if (exp == 0u) { *eb = 0; *fl = (uint8_t)(VF_NZ | ((w >> 31) ? 0u : VF_NN)); return; } // preserved subnormal
    int e = (int)(exp >> 23) - 127;
    *eb = (e + 1 < 0) ? 0u : (e + 1 > 127 ? 128u : (uint8_t)(e + 1));
    uint8_t f = VF_NZ;
    if (!(w >> 31)) { f |= VF_NN; if (e >= -60) f |= VF_POSN; }
    *fl = f;
    return;
  }
  if (o->code >= 256 && o->code < 512) {
    uint8_t e = vfb[o->code - 256];
    uint8_t f = vfl[o->code - 256];
    *eb = e;
    if (e <= 128) {
      if (o->abs) f |= VF_NN;
      if (o->neg) f &= (uint8_t)~(VF_NN | VF_POSN);
      *fl = f;
    }
  }
}
static int vConstPosNegCore(uint32_t lit, const uint32_t sconst[R_COUNT], const uint8_t sconstOk[R_COUNT], const Operand *o) {
  if (o->sel != 6) return 0;
  uint32_t w = 0;
  if (!opConstRaw(o->code, lit, sconst, sconstOk, &w)) return 0;
  uint32_t exp = w & 0x7f800000u;
  if (exp == 0u || exp == 0x7f800000u) return 0;
  if (o->abs) w &= 0x7fffffffu;
  if (o->neg) w ^= 0x80000000u;
  return (w >> 31) ? -1 : 1;
}
static void vFloatEvalVector(const Inst *i, int mode, const Row *r, const V *v,
                             const uint32_t sconst[R_COUNT], const uint8_t sconstOk[R_COUNT],
                             const uint8_t vfb[256], const uint8_t vfl[256],
                             uint8_t *p_eb, uint8_t *p_fl) {
  uint8_t out_eb = 255, out_fl = 0;
  char rt = r->type[0];
  int is_dpp = (i->form == FORM_DPP8 || i->form == FORM_DPP16);
  int ok_dst = !v->valid && !is_dpp && !(i->form == FORM_SDWA && v->dstSel != 6) && (rt == 'f' || rt == 'u' || rt == 'b');
  if (ok_dst) {
    uint8_t eb[3] = {255, 255, 255}, fl[3] = {0, 0, 0};
    for (int k = 0; k < v->n && k < 3; k++)
      vFloatClassCore(mode, i->literal, sconst, sconstOk, vfb, vfl, &v->s[k], 0, &eb[k], &fl[k]);
    const char *nm = r->name;
    if (!strcmp(nm, "v_mov_b32")) {
      out_eb = eb[0]; out_fl = fl[0];
    } else if (!strcmp(nm, "v_and_b32") || !strcmp(nm, "v_xor_b32") || !strcmp(nm, "v_or_b32")) {
      if (v->s[0].sel == 6 && v->s[1].sel == 6 && !v->s[0].neg && !v->s[0].abs && !v->s[1].neg && !v->s[1].abs) {
        uint32_t c0 = 0, c1 = 0;
        int ok0 = opConstRaw(v->s[0].code, i->literal, sconst, sconstOk, &c0);
        int ok1 = opConstRaw(v->s[1].code, i->literal, sconst, sconstOk, &c1);
        if (!strcmp(nm, "v_and_b32")) {
          if ((ok0 && c0 == 0u) || (ok1 && c1 == 0u)) { out_eb = 0; out_fl = VF_NN; }
          else if (ok0 && c0 == 0x7fffffffu) { out_eb = eb[1]; out_fl = eb[1] <= 128 ? (uint8_t)(fl[1] | VF_NN) : 0u; }
          else if (ok1 && c1 == 0x7fffffffu) { out_eb = eb[0]; out_fl = eb[0] <= 128 ? (uint8_t)(fl[0] | VF_NN) : 0u; }
        } else {
          if (ok0 && c0 == 0x80000000u) { out_eb = eb[1]; out_fl = eb[1] <= 128 ? (uint8_t)(fl[1] & VF_NZ) : 0u; }
          else if (ok1 && c1 == 0x80000000u) { out_eb = eb[0]; out_fl = eb[0] <= 128 ? (uint8_t)(fl[0] & VF_NZ) : 0u; }
        }
      }
    } else if (!strcmp(nm, "v_cndmask_b32")) {
      out_eb = eb[0] > eb[1] ? eb[0] : eb[1];
      out_fl = out_eb <= 128 ? (uint8_t)(fl[0] & fl[1]) : 0u;
    } else if (!strncmp(nm, "v_cvt_f32_ubyte", 15)) {
      out_eb = 8; out_fl = VF_NN;
    } else if (!strcmp(nm, "v_cvt_f32_u16")) {
      out_eb = 16; out_fl = VF_NN;
    } else if (!strcmp(nm, "v_cvt_f32_i16")) {
      out_eb = 16;
    } else if (!strcmp(nm, "v_cvt_f32_u32")) {
      out_eb = 32; out_fl = VF_NN;
    } else if (!strcmp(nm, "v_cvt_f32_i32")) {
      out_eb = 32;
    } else if (!strcmp(nm, "v_add_f32") || !strcmp(nm, "v_sub_f32") || !strcmp(nm, "v_subrev_f32")) {
      uint8_t m = eb[0] > eb[1] ? eb[0] : eb[1];
      if (m <= 126) {
        out_eb = (uint8_t)(m + 1);
        if (!strcmp(nm, "v_add_f32") && (fl[0] & VF_NN) && (fl[1] & VF_NN)) {
          out_fl = VF_NN;
          if ((fl[0] & VF_POSN) || (fl[1] & VF_POSN)) out_fl |= VF_POSN | VF_NZ;
        }
      }
    } else if (!strcmp(nm, "v_mul_f32") || !strcmp(nm, "v_mul_legacy_f32")) {
      if (eb[0] <= 127 && eb[1] <= 127 && (unsigned)eb[0] + (unsigned)eb[1] <= 127u) {
        out_eb = (uint8_t)(eb[0] + eb[1]);
        int sq = (v->s[0].sel == v->s[1].sel && v->s[0].code == v->s[1].code &&
                  v->s[0].neg == v->s[1].neg && v->s[0].abs == v->s[1].abs && v->s[0].code != 255);
        if (sq || ((fl[0] & VF_NN) && (fl[1] & VF_NN))) out_fl = VF_NN;
      }
    } else if (!strcmp(nm, "v_fma_f32") || !strcmp(nm, "v_mad_f32") || !strcmp(nm, "v_mad_legacy_f32") ||
               !strcmp(nm, "v_fmaak_f32") || !strcmp(nm, "v_madak_f32") ||
               !strcmp(nm, "v_fmamk_f32") || !strcmp(nm, "v_madmk_f32") ||
               !strcmp(nm, "v_fmac_f32") || !strcmp(nm, "v_mac_f32") || !strcmp(nm, "v_mac_legacy_f32")) {
      int mk = !strcmp(nm, "v_fmamk_f32") || !strcmp(nm, "v_madmk_f32");
      int mac = !strcmp(nm, "v_fmac_f32") || !strcmp(nm, "v_mac_f32") || !strcmp(nm, "v_mac_legacy_f32");
      int m1i = mk ? 2 : 1;
      uint8_t em0 = eb[0], em1 = eb[m1i];
      uint8_t fm0 = fl[0], fm1 = fl[m1i];
      uint8_t eadd = mk ? eb[1] : mac ? (v->dst < 256 ? vfb[v->dst] : 255u) : eb[2];
      uint8_t fadd = mk ? fl[1] : mac ? (v->dst < 256 ? vfl[v->dst] : 0u) : fl[2];
      uint8_t pe = (em0 <= 127 && em1 <= 127 && (unsigned)em0 + (unsigned)em1 <= 126u) ? (uint8_t)(em0 + em1) : 255u;
      uint8_t m = pe > eadd ? pe : eadd;
      if (m <= 126) {
        out_eb = (uint8_t)(m + 1);
        int sq = (v->s[0].sel == v->s[m1i].sel && v->s[0].code == v->s[m1i].code &&
                  v->s[0].neg == v->s[m1i].neg && v->s[0].abs == v->s[m1i].abs && v->s[0].code != 255);
        int pnn = sq || ((fm0 & VF_NN) && (fm1 & VF_NN));
        if (pnn && (fadd & VF_NN)) {
          out_fl = VF_NN;
          if (fadd & VF_POSN) out_fl |= VF_POSN | VF_NZ;
        }
      }
    } else if (!strcmp(nm, "v_min_f32") || !strcmp(nm, "v_max_f32")) {
      if (eb[0] <= 128 && eb[1] <= 128) {
        int isMax = !strcmp(nm, "v_max_f32");
        if (!isMax && (fl[0] & VF_NN) && (fl[1] & VF_NN)) {
          out_eb = eb[0] < eb[1] ? eb[0] : eb[1];
          out_fl = (uint8_t)(fl[0] & fl[1]);
        } else {
          out_eb = eb[0] > eb[1] ? eb[0] : eb[1];
          out_fl = isMax ? (uint8_t)((fl[0] & fl[1]) | ((fl[0] | fl[1]) & (VF_NN | VF_POSN)))
                         : (uint8_t)(fl[0] & fl[1]);
          if (isMax && (out_fl & VF_POSN)) out_fl |= VF_NZ | VF_NN;
        }
        int want = isMax ? 1 : -1;
        if (vConstPosNegCore(i->literal, sconst, sconstOk, &v->s[0]) == want ||
            vConstPosNegCore(i->literal, sconst, sconstOk, &v->s[1]) == want) {
          out_fl |= VF_NZ;
          if (isMax) out_fl |= VF_NN;
        }
      }
    } else if (!strcmp(nm, "v_min3_f32") || !strcmp(nm, "v_max3_f32") || !strcmp(nm, "v_med3_f32")) {
      if (eb[0] <= 128 && eb[1] <= 128 && eb[2] <= 128) {
        if (!strcmp(nm, "v_med3_f32")) {
          uint8_t hi = eb[0] > eb[1] ? eb[0] : eb[1], lo = eb[0] > eb[1] ? eb[1] : eb[0];
          out_eb = eb[2] > hi ? hi : (eb[2] > lo ? eb[2] : lo);
          int nnCnt = ((fl[0] & VF_NN) ? 1 : 0) + ((fl[1] & VF_NN) ? 1 : 0) + ((fl[2] & VF_NN) ? 1 : 0);
          int posCnt = ((fl[0] & VF_POSN) ? 1 : 0) + ((fl[1] & VF_POSN) ? 1 : 0) + ((fl[2] & VF_POSN) ? 1 : 0);
          out_fl = (uint8_t)(fl[0] & fl[1] & fl[2]);
          if (nnCnt >= 2) out_fl |= VF_NN;
          if (posCnt >= 2) out_fl |= VF_POSN | VF_NZ | VF_NN;
        } else {
          uint8_t m = eb[0] > eb[1] ? eb[0] : eb[1];
          out_eb = m > eb[2] ? m : eb[2];
          out_fl = (uint8_t)(fl[0] & fl[1] & fl[2]);
          if (!strcmp(nm, "v_max3_f32")) {
            out_fl |= (uint8_t)((fl[0] | fl[1] | fl[2]) & (VF_NN | VF_POSN));
            if (out_fl & VF_POSN) out_fl |= VF_NZ | VF_NN;
          }
        }
      }
    } else if (!strcmp(nm, "v_sin_f32") || !strcmp(nm, "v_cos_f32")) {
      if (eb[0] <= 128) out_eb = 0;
    } else if (!strcmp(nm, "v_fract_f32")) {
      if (eb[0] <= 128) { out_eb = 0; out_fl = VF_NN; }
    } else if (!strcmp(nm, "v_trunc_f32")) {
      if (eb[0] <= 128) { out_eb = eb[0]; out_fl = (uint8_t)(fl[0] & VF_NN); }
    } else if (!strcmp(nm, "v_floor_f32") || !strcmp(nm, "v_ceil_f32") || !strcmp(nm, "v_rndne_f32")) {
      if (eb[0] <= 126) { out_eb = (uint8_t)(eb[0] + 1); out_fl = (uint8_t)(fl[0] & VF_NN); }
    } else if (!strcmp(nm, "v_sqrt_f32")) {
      if (eb[0] <= 128 && (fl[0] & VF_NN)) {
        out_eb = eb[0] <= 127 ? (uint8_t)((eb[0] + 1u) / 2u) : 64u;
        out_fl = (uint8_t)(VF_NN | ((fl[0] & VF_POSN) ? (VF_POSN | VF_NZ) : 0u));
      }
    } else if (!strcmp(nm, "v_rcp_f32") || !strcmp(nm, "v_rcp_iflag_f32")) {
      if (eb[0] <= 128 && (fl[0] & VF_POSN)) {
        out_eb = 60;
        out_fl = (uint8_t)(VF_NN | (eb[0] <= 60 ? (VF_POSN | VF_NZ) : (eb[0] <= 125 ? VF_NZ : 0u)));
      }
    } else if (!strcmp(nm, "v_rsq_f32")) {
      if (eb[0] <= 128 && (fl[0] & VF_POSN)) {
        out_eb = 30;
        out_fl = (uint8_t)(VF_NN | VF_NZ | (eb[0] <= 120 ? VF_POSN : 0u));
      }
    } else if (!strcmp(nm, "v_exp_f32")) {
      if (eb[0] <= 6) {
        out_eb = (uint8_t)(1u << eb[0]);
        out_fl = (uint8_t)(VF_NN | VF_NZ | (eb[0] <= 5 ? VF_POSN : 0u));
      }
    } else if (!strcmp(nm, "v_log_f32")) {
      if (eb[0] <= 128 && (fl[0] & VF_POSN)) { out_eb = 7; out_fl = 0; }
    }
    if (rt == 'f') {
      if (v->omod == 1) { out_eb = out_eb <= 126 ? (uint8_t)(out_eb + 1) : 255u; if (out_eb > 128) out_fl = 0; }
      else if (v->omod == 2) { out_eb = out_eb <= 125 ? (uint8_t)(out_eb + 2) : 255u; if (out_eb > 128) out_fl = 0; }
      else if (v->omod == 3) { out_fl &= VF_NN; }
      if (v->clamp) {
        if (out_eb <= 128) {
          out_eb = 0;
          out_fl = (uint8_t)(VF_NN | ((out_fl & VF_POSN) ? (VF_POSN | VF_NZ) : 0u));
        } else {
          out_fl = 0;
        }
      }
    }
  }
  if (out_eb > 128) out_fl = 0;
  *p_eb = out_eb;
  *p_fl = out_fl;
}
static void updateVFloat(C *c, const Row *r, const V *v) {
  c->vfUpdated = 1;
  uint8_t out_eb = 255, out_fl = 0;
  vFloatEvalVector(&c->now->i, c->mode, r, v, c->sconst, c->sconstOk, c->vfb, c->vfnz, &out_eb, &out_fl);
  if (v->dst < 256) { c->vfb[v->dst] = out_eb; c->vfnz[v->dst] = out_fl; }
  char rt = r->type[0];
  if (rt == 'U' || rt == 'L' || rt == 'D') {
    if (v->dst + 1 < 256) { c->vfb[v->dst + 1] = 255; c->vfnz[v->dst + 1] = 0; }
  }
}
static void vFloatWriteDst(uint8_t vfb[256], uint8_t vfl[256], unsigned dst, uint8_t out_eb, uint8_t out_fl, int fullExec) {
  if (dst >= 256) return;
  if (fullExec) {
    vfb[dst] = out_eb;
    vfl[dst] = out_eb <= 128 ? out_fl : 0u;
  } else {
    uint8_t neb = vfb[dst] > out_eb ? vfb[dst] : out_eb;
    uint8_t nfl = neb <= 128 ? (uint8_t)(vfl[dst] & out_fl) : 0u;
    vfb[dst] = neb;
    vfl[dst] = nfl;
  }
}
// Whole-wave sound transfer function for L3b-2d whole-CFG float-finiteness flow (zero mutation of C).
void vFloatStepOp(const C *c, const Op *op, int mode, int fullExec,
                  const uint32_t sconst[R_COUNT], const uint8_t sconstOk[R_COUNT],
                  uint8_t vfb[256], uint8_t vfl[256]) {
  (void)c;
  const Inst *i = &op->i;
  int e = i->row->enc;
  const char *nm = i->row->name;
  if (!strcmp(nm, "s_setreg_b32") || !strcmp(nm, "s_setreg_imm32_b32") ||
      !strcmp(nm, "s_denorm_mode") || !strcmp(nm, "s_round_mode")) {
    memset(vfb, 255, 256); memset(vfl, 0, 256); return;
  }
  if (e == E_VOP1 || e == E_VOP2 || e == E_VOP3 || e == E_VOP3P) {
    if (!strcmp(nm, "v_nop")) return;
    if (!strncmp(nm, "v_movrel", 8)) { memset(vfb, 255, 256); memset(vfl, 0, 256); return; }
    if (!strcmp(nm, "v_swap_b32")) {
      unsigned d = instField(i, 17, 8), s0 = instField(i, 0, 9);
      if (d < 256) vfb[d] = 255, vfl[d] = 0;
      if (s0 >= 256 && s0 < 512) vfb[s0 - 256] = 255, vfl[s0 - 256] = 0;
      return;
    }
    if (!strncmp(nm, "v_cmp", 5) || !strcmp(nm, "v_readfirstlane_b32") || !strcmp(nm, "v_readlane_b32")) return;
    const Row *r = (e != E_VOP3P) ? find(nm) : NULL;
    if (r) {
      V v = {.r = r, .n = (int)strlen(r->type) - 1, .dstSel = 6};
      for (int k = 0; k < 4; k++) v.s[k].sel = 6;
      unsigned code[4] = {0};
      int constant = !strncmp(r->name, "v_fmaak", 7) || !strncmp(r->name, "v_fmamk", 7) ||
                     !strncmp(r->name, "v_madak", 7) || !strncmp(r->name, "v_madmk", 7);
      if (e == E_VOP3) {
        v.dst = instField(i, 0, 8);
        v.clamp = instField(i, 15, 1);
        v.omod = instField(i, 59, 2);
        code[0] = instField(i, 32, 9);
        code[1] = instField(i, 41, 9);
        code[2] = instField(i, 50, 9);
        for (int k = 0; k < 3; k++) {
          v.s[k].neg = (int)(instField(i, 61, 3) >> k & 1u);
          v.s[k].abs = (int)(instField(i, 8, 3) >> k & 1u);
        }
        v.opsel = instField(i, 11, 4);
      } else {
        v.dst = instField(i, 17, 8);
        code[0] = instField(i, 0, 9);
        code[1] = 256u + instField(i, 9, 8);
        code[2] = R_VCC;
        if (i->form == FORM_SDWA) {
          uint32_t w = i->word[1];
          code[0] = (w & 255u) | ((w >> 23 & 1u) ? 0u : 256u);
          if (w >> 31) code[1] &= 255u;
          v.s[0].sel = (int)(w >> 16 & 7u); v.s[0].sext = (int)(w >> 19 & 1u);
          v.s[0].neg = (int)(w >> 20 & 1u); v.s[0].abs = (int)(w >> 21 & 1u);
          v.s[1].sel = (int)(w >> 24 & 7u); v.s[1].sext = (int)(w >> 27 & 1u);
          v.s[1].neg = (int)(w >> 28 & 1u); v.s[1].abs = (int)(w >> 29 & 1u);
          v.dstSel = (int)(w >> 8 & 7u); v.dstUnused = (int)(w >> 11 & 3u);
          v.clamp = w >> 13 & 1u; v.omod = w >> 14 & 3u;
        } else if (i->form == FORM_DPP16) {
          uint32_t w = i->word[1];
          v.s[0].neg = (int)(w >> 20 & 1u); v.s[0].abs = (int)(w >> 21 & 1u);
          v.s[1].neg = (int)(w >> 22 & 1u); v.s[1].abs = (int)(w >> 23 & 1u);
        }
      }
      int nsrc = constant ? 2 : v.n;
      for (int k = 0; k < nsrc && k < 4; k++) {
        v.s[k].code = code[k];
        if (is16(r->type[1 + k]) && e == E_VOP3 && (v.opsel >> k & 1u)) v.s[k].sel = 5;
      }
      if (constant) { v.s[2].code = 255u; v.s[2].sel = 6; }
      uint8_t out_eb = 255, out_fl = 0;
      vFloatEvalVector(i, mode, r, &v, sconst, sconstOk, vfb, vfl, &out_eb, &out_fl);
      int strong = fullExec && !(i->form == FORM_DPP8 || i->form == FORM_DPP16) && !(i->form == FORM_SDWA && v.dstSel != 6);
      vFloatWriteDst(vfb, vfl, v.dst, out_eb, out_fl, strong);
      char rt = r->type[0];
      if (rt == 'U' || rt == 'L' || rt == 'D') vFloatWriteDst(vfb, vfl, v.dst + 1, 255, 0, 0);
      return;
    }
    unsigned vd = (e == E_VOP3 || e == E_VOP3P) ? instField(i, 0, 8) : instField(i, 17, 8);
    if (vd < 256) vfb[vd] = 255, vfl[vd] = 0;
    if (vd + 1 < 256 && (strstr(nm, "_f64") || strstr(nm, "_b64") || strstr(nm, "_i64") || strstr(nm, "_u64") || !strcmp(nm, "v_mad_u64_u32")))
      vfb[vd + 1] = 255, vfl[vd + 1] = 0;
  } else if (e == E_VINTRP) {
    unsigned vd = instField(i, 18, 8);
    if (vd < 256) vfb[vd] = 255, vfl[vd] = 0;
  } else if (e == E_MUBUF || e == E_MTBUF || e == E_FLAT || e == E_FLAT_GLBL || e == E_FLAT_SCRATCH || e == E_MIMG || e == E_DS) {
    unsigned nw = gpucMemWriteDwords(i);
    unsigned vd = (e == E_MUBUF || e == E_MTBUF || e == E_MIMG) ? instField(i, 40, 8) : instField(i, 56, 8);
    for (unsigned j = 0; j < nw && vd + j < 256; j++) vfb[vd + j] = 255, vfl[vd + j] = 0;
  }
}
static int vUniSrcOk(unsigned code, char t, const uint8_t uni[R_COUNT], const uint8_t uniMask[R_COUNT], const uint8_t vuni[256]) {
  if (t == 'm') return code == 128u || code == 193u || (code < R_SCC && code != R_NULL && uniMask[code]);
  int is64 = (t == 'U' || t == 'L' || t == 'D');
  if (code >= 256u && code < 512u) {
    unsigned v = code - 256u;
    if (is64) return (v + 1u < 256u) && vuni[v] == UNI_UNIF && vuni[v + 1u] == UNI_UNIF;
    return vuni[v] == UNI_UNIF;
  }
  if ((code >= 128u && code <= 208u) || (code >= 240u && code <= 248u) || code == 255u || code == R_NULL) return 1;
  if (code == 253u) return uni[R_SCC] == UNI_UNIF;
  if (code < R_SCC) {
    if (is64) return (code + 1u < R_SCC) && uni[code] == UNI_UNIF && uni[code + 1u] == UNI_UNIF;
    return uni[code] == UNI_UNIF;
  }
  return 0;
}
static void vUniSetMask(const C *c, unsigned sdst, uint8_t val, uint8_t uniMask[R_COUNT]) {
  if (sdst >= R_SCC || sdst == R_NULL) return;
  uniMask[sdst] = val;
  if (c->wave64 && sdst + 1u < R_SCC) uniMask[sdst + 1u] = val;
}
void vUniStepVector(const C *c, const Op *op, int allActExec, const uint8_t uni[R_COUNT], uint8_t uniMask[R_COUNT], uint8_t vuni[256]) {
  const Inst *i = &op->i;
  int e = i->row->enc;
  const char *nm = i->row->name;
  if (e != E_VOP1 && e != E_VOP2 && e != E_VOPC && e != E_VOP3 && e != E_VOP3P) return;
  if (!strcmp(nm, "v_nop") || !strcmp(nm, "v_readfirstlane_b32") || !strcmp(nm, "v_readlane_b32")) return;
  if (!strncmp(nm, "v_movrel", 8)) { memset(vuni, UNI_DIV, 256u); return; }
  if (!strcmp(nm, "v_swap_b32")) {
    unsigned d = instField(i, 17, 8), s0 = instField(i, 0, 9);
    if (allActExec && !i->form && d < 256u && s0 >= 256u && s0 < 512u) {
      uint8_t t = vuni[d]; vuni[d] = vuni[s0 - 256u]; vuni[s0 - 256u] = t;
    } else {
      if (d < 256u) vuni[d] = UNI_DIV;
      if (s0 >= 256u && s0 < 512u) vuni[s0 - 256u] = UNI_DIV;
    }
    return;
  }
  if (!strncmp(nm, "v_cmpx_", 7)) return; // R_EXEC already cleared in uniStep
  if (!strncmp(nm, "v_cmp_", 6)) {
    unsigned sdst = (e == E_VOP3) ? instField(i, 0, 7) : R_VCC;
    unsigned s0 = (e == E_VOP3) ? instField(i, 32, 9) : instField(i, 0, 9);
    unsigned s1 = (e == E_VOP3) ? instField(i, 41, 9) : (256u + instField(i, 9, 8));
    int isClass64 = !strcmp(nm, "v_cmp_class_f64");
    char t0 = (isClass64 || strstr(nm, "64")) ? 'U' : 'u';
    char t1 = (!isClass64 && strstr(nm, "64")) ? 'U' : 'u';
    uint8_t ok = (allActExec && !i->form && vUniSrcOk(s0, t0, uni, uniMask, vuni) && vUniSrcOk(s1, t1, uni, uniMask, vuni)) ? 1u : 0u;
    vUniSetMask(c, sdst, ok, uniMask);
    return;
  }
  if (e == E_VOP3P) {
    unsigned vd = instField(i, 0, 8);
    if (vd >= 256u) return;
    unsigned c0 = instField(i, 32, 9), c1 = instField(i, 41, 9), c2 = instField(i, 50, 9);
    int is3 = !strncmp(nm, "v_fma_mix", 9) || !strcmp(nm, "v_pk_fma_f16");
    int keepHalf = !strcmp(nm, "v_fma_mixlo_f16") || !strcmp(nm, "v_fma_mixhi_f16");
    int ok = allActExec && !i->form &&
             vUniSrcOk(c0, 'u', uni, uniMask, vuni) &&
             vUniSrcOk(c1, 'u', uni, uniMask, vuni) &&
             (!is3 || vUniSrcOk(c2, 'u', uni, uniMask, vuni)) &&
             (!keepHalf || vuni[vd] == UNI_UNIF);
    vuni[vd] = ok ? UNI_UNIF : UNI_DIV;
    return;
  }
  if (!strcmp(nm, "v_add_co_u32") || !strcmp(nm, "v_sub_co_u32") || !strcmp(nm, "v_subrev_co_u32") ||
      !strcmp(nm, "v_add_co_ci_u32") || !strcmp(nm, "v_sub_co_ci_u32") || !strcmp(nm, "v_subrev_co_ci_u32")) {
    int hasCi = (strstr(nm, "_ci_") != NULL);
    unsigned vd = (e == E_VOP3) ? instField(i, 0, 8) : instField(i, 17, 8);
    unsigned sdst = (e == E_VOP3) ? instField(i, 8, 7) : R_VCC;
    unsigned s0 = (e == E_VOP3) ? instField(i, 32, 9) : instField(i, 0, 9);
    unsigned s1 = (e == E_VOP3) ? instField(i, 41, 9) : (256u + instField(i, 9, 8));
    unsigned s2 = (e == E_VOP3) ? instField(i, 50, 9) : R_VCC;
    int ok = allActExec && !i->form &&
             vUniSrcOk(s0, 'u', uni, uniMask, vuni) &&
             vUniSrcOk(s1, 'u', uni, uniMask, vuni) &&
             (!hasCi || vUniSrcOk(s2, 'm', uni, uniMask, vuni));
    if (vd < 256u) vuni[vd] = ok ? UNI_UNIF : UNI_DIV;
    vUniSetMask(c, sdst, ok ? 1u : 0u, uniMask);
    return;
  }
  if (!strcmp(nm, "v_mad_u64_u32")) {
    unsigned vd = instField(i, 0, 8), sdst = instField(i, 8, 7);
    unsigned s0 = instField(i, 32, 9), s1 = instField(i, 41, 9), s2 = instField(i, 50, 9);
    int ok = allActExec && !i->form &&
             vUniSrcOk(s0, 'u', uni, uniMask, vuni) &&
             vUniSrcOk(s1, 'u', uni, uniMask, vuni) &&
             vUniSrcOk(s2, 'U', uni, uniMask, vuni);
    if (vd < 256u) vuni[vd] = ok ? UNI_UNIF : UNI_DIV;
    if (vd + 1u < 256u) vuni[vd + 1u] = ok ? UNI_UNIF : UNI_DIV;
    vUniSetMask(c, sdst, ok ? 1u : 0u, uniMask);
    return;
  }
  if (!strncmp(nm, "v_interp", 8) || !strncmp(nm, "v_mbcnt_", 8) || !strcmp(nm, "v_writelane_b32") ||
      !strncmp(nm, "v_permlane", 10) || !strncmp(nm, "v_swizzle", 9) || !strncmp(nm, "v_mqsad", 7)) {
    unsigned vd = (e == E_VOP3) ? instField(i, 0, 8) : instField(i, 17, 8);
    if (vd < 256u) vuni[vd] = UNI_DIV;
    if (vd + 1u < 256u && (strstr(nm, "_b64") || strstr(nm, "_u64"))) vuni[vd + 1u] = UNI_DIV;
    return;
  }
  const Row *r = find(nm);
  if (r) {
    unsigned vd = (e == E_VOP3) ? instField(i, 0, 8) : instField(i, 17, 8);
    char rt = r->type[0];
    int is64d = (rt == 'U' || rt == 'L' || rt == 'D');
    int ok = allActExec && !i->form;
    if (ok) {
      int constant = !strncmp(nm, "v_fmaak", 7) || !strncmp(nm, "v_fmamk", 7) || !strncmp(nm, "v_madak", 7) || !strncmp(nm, "v_madmk", 7);
      int nsrc = constant ? 2 : (int)strlen(r->type) - 1;
      unsigned code[3];
      if (e == E_VOP3) {
        code[0] = instField(i, 32, 9); code[1] = instField(i, 41, 9); code[2] = instField(i, 50, 9);
      } else {
        code[0] = instField(i, 0, 9); code[1] = 256u + instField(i, 9, 8); code[2] = R_VCC;
      }
      for (int k = 0; k < nsrc && k < 3; k++) {
        if (!vUniSrcOk(code[k], r->type[1 + k], uni, uniMask, vuni)) { ok = 0; break; }
      }
      if (ok && (is16(rt) || (r->expr && strstr(r->expr, ", d)")))) {
        if (vd >= 256u || vuni[vd] != UNI_UNIF) ok = 0;
      }
      if (ok && r->expr) {
        for (const char *p = r->expr; *p; p++) {
          int wprev = (p > r->expr) && vIdChar(p[-1]);
          int wnext = vIdChar(p[1]) || p[1] == '(';
          if (*p == 'd' && !wprev && !wnext) {
            if (vd >= 256u || vuni[vd] != UNI_UNIF) ok = 0;
            break;
          }
        }
      }
    }
    if (vd < 256u) vuni[vd] = ok ? UNI_UNIF : UNI_DIV;
    if (is64d && vd + 1u < 256u) vuni[vd + 1u] = ok ? UNI_UNIF : UNI_DIV;
    return;
  }
  unsigned vd = (e == E_VOP3) ? instField(i, 0, 8) : instField(i, 17, 8);
  if (vd < 256u) vuni[vd] = UNI_DIV;
  if (vd + 1u < 256u && (strstr(nm, "_f64") || strstr(nm, "_b64") || strstr(nm, "_i64") || strstr(nm, "_u64")))
    vuni[vd + 1u] = UNI_DIV;
}
static void arithmetic(C *c, const Row *r) {
  const Inst *i = &c->now->i;
  V v = {.r = r, .n = (int)strlen(r->type) - 1, .dstSel = 6};
  int constant = !strncmp(r->name, "v_fmaak", 7) || !strncmp(r->name, "v_fmamk", 7) || !strncmp(r->name, "v_madak", 7) || !strncmp(r->name, "v_madmk", 7), n = v.n, id = ++c->label;
  if (constant) v.n = 2;
  read(c, &v);
  if (constant) v.s[2] = (Operand){.text = tmp(c, "0x%xu", i->literal), .sel = 6, .code = 255}, v.n = n;
  int half = r->type[0] == 'h', rtz = half && c->pass != PASS_REGS && (c->mode & 12) == 12;
  if (half && c->pass != PASS_REGS) { if (!modeKnown(c, 12)) refuse(c, "f16 rounding depends on the path"); if ((c->mode & 12) && !rtz) refuse(c, "a rounding mode"); }
  if (strchr(r->type, 'D') && c->pass != PASS_REGS) { if (!modeKnown(c, 12) || (c->mode & 12) != 0) refuse(c, "f64 rounding mode"); }
  const char *e = r->expr;
  if (c->fastMath && c->pass == PASS_TEXT &&
      (!strcmp(r->name, "v_mul_legacy_f32") || !strcmp(r->name, "v_mad_legacy_f32") || !strcmp(r->name, "v_mac_legacy_f32"))) {
    int is_dpp = (i->form == FORM_DPP8 || i->form == FORM_DPP16);
    uint8_t eb0 = 255, fl0 = 0, eb1 = 255, fl1 = 0;
    vFloatClassCore(c->mode, i->literal, c->sconst, c->sconstOk, c->vfb, c->vfnz, &v.s[0], is_dpp, &eb0, &fl0);
    vFloatClassCore(c->mode, i->literal, c->sconst, c->sconstOk, c->vfb, c->vfnz, &v.s[1], 0, &eb1, &fl1);
    int same = (!v.valid && !is_dpp && v.s[0].sel == v.s[1].sel && v.s[0].code == v.s[1].code && v.s[0].code != 255);
    int is_mul = !strcmp(r->name, "v_mul_legacy_f32");
    int is_mad = !strcmp(r->name, "v_mad_legacy_f32");
    if (same || (fl0 & VF_NZ) || (fl1 & VF_NZ) || (eb0 <= 128 && eb1 <= 128)) {
      e = is_mul ? "g_mul(a, b)" : is_mad ? "g_mad(a, b, c)" : "g_mad(a, b, d)";
    } else if (eb0 <= 128) {
      e = is_mul ? "g_mulleg_f1(a, b)" : is_mad ? "g_madleg_f1(a, b, c)" : "g_madleg_f1(a, b, d)";
    } else if (eb1 <= 128) {
      e = is_mul ? "g_mulleg_f1(b, a)" : is_mad ? "g_madleg_f1(b, a, c)" : "g_madleg_f1(b, a, d)";
    }
  }
  if (c->pass == PASS_TEXT) {
    uint32_t cb = 0, cc = 0;
    if (!strcmp(r->name, "v_bfe_u32") && vConstVal(c, &v.s[1], &cb) && vConstVal(c, &v.s[2], &cc)) {
      uint32_t o = cb & 31u, w = cc & 31u;
      e = w == 0u ? "0u"
        : o + w >= 32u ? (o ? tmp(c, "(a >> %uu)", o) : "a")
        : o == 0u ? tmp(c, "(a & 0x%xu)", (1u << w) - 1u)
        : tmp(c, "extract_bits(a, %uu, %uu)", o, w);
    } else if (!strcmp(r->name, "v_bfe_i32") && vConstVal(c, &v.s[1], &cb) && vConstVal(c, &v.s[2], &cc)) {
      uint32_t o = cb & 31u, w = cc & 31u;
      e = w == 0u ? "0"
        : o + w >= 32u ? (o ? tmp(c, "(a >> %uu)", o) : "a")
        : tmp(c, "extract_bits(a, %uu, %uu)", o, w);
    } else if (!strcmp(r->name, "v_alignbit_b32") && vConstVal(c, &v.s[2], &cc)) {
      uint32_t sh = cc & 31u;
      e = sh == 0u ? "b" : tmp(c, "((a << %uu) | (b >> %uu))", 32u - sh, sh);
    } else if (!strcmp(r->name, "v_alignbyte_b32") && vConstVal(c, &v.s[2], &cc)) {
      uint32_t sh = (cc & 3u) * 8u;
      e = sh == 0u ? "b" : tmp(c, "((a << %uu) | (b >> %uu))", 32u - sh, sh);
    } else if (!strcmp(r->name, "v_perm_b32") && vConstVal(c, &v.s[2], &cc)) {
      unsigned sb[4] = {cc & 255u, (cc >> 8) & 255u, (cc >> 16) & 255u, cc >> 24};
      int simple = 1;
      for (int k = 0; k < 4; k++) if (sb[k] >= 8u && sb[k] <= 11u) { simple = 0; break; }
      if (simple) {
        const char *be[4];
        for (int k = 0; k < 4; k++) {
          unsigned s = sb[k];
          if (s > 12u) be[k] = "uchar(255u)";
          else if (s == 12u) be[k] = "uchar(0u)";
          else if (s < 4u) be[k] = s ? tmp(c, "uchar(b >> %uu)", s * 8u) : "uchar(b)";
          else be[k] = (s - 4u) ? tmp(c, "uchar(a >> %uu)", (s - 4u) * 8u) : "uchar(a)";
        }
        e = tmp(c, "as_type<uint>(uchar4(%s, %s, %s, %s))", be[0], be[1], be[2], be[3]);
      }
    }
  }
  char *rtzExpr = 0;
  if (half) { // nearest @ toward zero
    const char *bar = strchr(e, '@');
    if (bar) e = rtzExpr = tmp(c, "%.*s", rtz ? (int)strlen(bar + 1) : (int)(bar - e), rtz ? bar + 1 : e);
    else if (rtz) refuse(c, "f16 toward zero");
  } else if (strchr(r->type, 'f')) { // native flush @ preserved denormals
    if (c->pass != PASS_REGS && !modeKnown(c, 0x30)) refuse(c, "f32 denormals depend on the path");
    int keep = c->pass != PASS_REGS && (c->mode & 0x30);
    const char *bar = strchr(e, '@');
    if (keep && (!bar || v.clamp || v.omod)) refuse(c, "f32 denormals");
    if (bar) e = keep ? bar + 1 : tmp(c, "%.*s", (int)(bar - e), e);
  }
  if (c->pass != PASS_REGS && half && strchr(r->type + 1, 'f') && (!modeKnown(c, 0x30) || (c->mode & 0x30))) refuse(c, "f32 denormals");
  for (int k = 0; k < v.n; k++) (void)value(c, &v, k, r->type[1 + k]);
  int pure = !v.valid && !v.compare && !v.sdst;
  // Compact single-line emission for pure 32-bit/16-bit ALU ops when each operand is referenced at most once.
  if (c->pass == PASS_TEXT && pure && r->type[0] != 'U' && r->type[0] != 'L' && r->type[0] != 'D') {
    int cnt[4] = {0};
    for (const char *p = e; *p; p++) {
      int word = p > e && vIdChar(p[-1]);
      int next = vIdChar(p[1]) || p[1] == '(';
      if (*p >= 'a' && *p <= 'd' && !word && !next) cnt[*p - 'a']++;
    }
    if (cnt[0] <= 1 && cnt[1] <= 1 && cnt[2] <= 1 && cnt[3] <= 1) {
      const char *vals[4] = {0};
      for (int k = 0; k < v.n && k < 3; k++) vals[k] = vWrapAtom(c, value(c, &v, k, r->type[1 + k]));
      if (cnt[3]) {
        V o = {.s = {{.text = vop(c, v.dst), .sel = v.opsel & 8 && is16(r->type[0]) ? 5 : 6, .code = 256}}};
        vals[3] = vWrapAtom(c, value(c, &o, 0, r->type[0]));
      }
      size_t cap = strlen(e) + 32;
      for (int k = 0; k < 4; k++) if (vals[k]) cap += strlen(vals[k]);
      char *expr = tmp(c, "%*s", (int)cap, ""), *q = expr;
      for (const char *p = e; *p; p++) {
        int word = p > e && vIdChar(p[-1]);
        int next = vIdChar(p[1]) || p[1] == '(';
        if (*p >= 'a' && *p <= 'd' && !word && !next && vals[*p - 'a']) q += sprintf(q, "%s", vals[*p - 'a']);
        else *q++ = *p;
      }
      *q = 0;
      write(c, &v, r->type[0], finish(c, &v, r->type[0], expr));
      if (c->fastMath) updateVFloat(c, r, &v);
      c->pureLane = 1;
      return;
    }
  }
  int tid = pure ? 0 : id;
  if (pure) emitLane(c, "{");
  openTemps(c, &v, r->type, tid, 0);
  int old = 0;
  for (const char *p = e; *p; p++) if (*p == 'd' && (p == e || strchr(" (,", p[-1])) && strchr(" ),", p[1] ? p[1] : ' ')) old = 1;
  if (old) { V o = {.s = {{.text = vop(c, v.dst), .sel = v.opsel & 8 && is16(r->type[0]) ? 5 : 6, .code = 256}}}; emitLane(c, "%s d%d = %s;", cname(r->type[0]), tid, value(c, &o, 0, r->type[0])); }
  emitLane(c, "%s r%d = %s;", cname(r->type[0]), tid, finish(c, &v, r->type[0], rename_(c, e, tid)));
  write(c, &v, r->type[0], tmp(c, "r%d", tid));
  if (c->pass == PASS_TEXT && c->fastMath) updateVFloat(c, r, &v);
  if (pure) { emitLane(c, "}"); c->pureLane = 1; }
}
// comparisons
static int compare(C *c) {
  const char *n = NAME(c), *op;
  int x = 0;
  if (!strncmp(n, "v_cmpx_", 7)) x = 1, op = n + 7; else if (!strncmp(n, "v_cmp_", 6)) op = n + 6; else return 0;
  char kind[12], t[3] = "??", type;
  if (sscanf(op, "%11[a-z]_%*s", kind) != 1) return 0;
  const char *ty = strrchr(op, '_') + 1;
  type = !strcmp(ty, "f32") ? 'f' : !strcmp(ty, "f16") ? 'h' : !strcmp(ty, "i32") ? 'i' : !strcmp(ty, "u32") ? 'u' : !strcmp(ty, "u16") ? 'w' : !strcmp(ty, "i16") ? 's' : !strcmp(ty, "u64") ? 'U' : !strcmp(ty, "i64") ? 'L' : 0;
  if (!type) return 0;
  if (type == 'f' && c->pass != PASS_REGS && (!modeKnown(c, 0x30) || (c->mode & 0x30))) refuse(c, "f32 denormals");
  int isClass = !strcmp(kind, "class");
  if (isClass && type != 'f') return 0;
  t[0] = t[1] = type;
  char types[4] = {'m', t[0], t[1], 0};
  if (isClass) types[1] = 'b', types[2] = 'u';
  Row row = {n, types, 0};
  V v = {.r = &row, .n = 2, .sdst = 0, .compare = 1};
  const Inst *i = &c->now->i;
  read(c, &v);
  unsigned to = i->row->enc == E_VOP3 ? F_(0, 8) : v.compare & 2 ? v.sdst : R_VCC;
  if (i->row->enc == E_VOP3 && (F_(59, 2) || F_(15, 1))) refuse(c, "modifiers of a comparison");
  if (x) to = R_EXEC;
  const char *a = value(c, &v, 0, types[1]), *b = value(c, &v, 1, types[2]), *e = execMask(c), *r;
  static const struct { const char *k, *f; } F[] = {{"f", "false"}, {"lt", "%s < %s"}, {"eq", "%s == %s"}, {"le", "%s <= %s"}, {"gt", "%s > %s"}, {"ge", "%s >= %s"},
    {"lg", "g_lg(%s, %s)"}, {"o", "!g_un(%s, %s)"}, {"u", "g_un(%s, %s)"}, {"nge", "!(%s >= %s)"}, {"nlg", "!g_lg(%s, %s)"}, {"ngt", "!(%s > %s)"}, {"nle", "!(%s <= %s)"},
    {"neq", "!(%s == %s)"}, {"nlt", "!(%s < %s)"}, {"ne", "%s != %s"}, {"tru", "true"}, {"t", "true"}, {"class", "g_class(%s, %s)"}};
  unsigned k = 0;
  while (k < sizeof F / sizeof *F && strcmp(F[k].k, kind)) k++;
  if (k == sizeof F / sizeof *F) return 0;
#pragma clang diagnostic ignored "-Wformat-nonliteral"
#pragma clang diagnostic ignored "-Wformat-security"
  r = tmp(c, F[k].f, a, b);
  if (c->pass == PASS_TEXT && to != R_EXEC && to != R_NULL && !liveAfter(c, to) && (!c->wave64 || !liveAfter(c, to + 1))) {
    c->sconstOk[to] = 0; c->version[to] = ++c->versions;
    if (c->wave64) { c->sconstOk[to + 1] = 0; c->version[to + 1] = ++c->versions; }
    return 1;
  }
  int tg_unif_cmp = c->tg64 && c->hasTgLocalVcc && !c->whole && c->reducible && !x && i->row->enc == E_VOP3 && i->form == FORM_PLAIN &&
                    instField(i, 32, 9) < 256 && instField(i, 41, 9) < 256 &&
                    to + 1 < R_SCC && to != R_NULL && !(to & 1);
  int can_coalesce = c->pass == PASS_TEXT && c->guarded && (!c->dual || c->inIsland) &&
                     !tg_unif_cmp &&
                     to != R_EXEC && to != R_NULL && !v.valid &&
                     !regHas(&c->guardReadS, to) && !regHas(&c->guardDefS, to) && !regHas(&c->now->use, to) &&
                     (!c->wave64 || (!regHas(&c->guardReadS, to + 1) && !regHas(&c->guardDefS, to + 1) && !regHas(&c->now->use, to + 1)));
  if (can_coalesce) {
    wrMInGuard(c, to, r);
  } else {
    wrM(c, to, tmp(c, "%s && (%s)", e, r));
  }
  if (c->pass == PASS_TEXT && tg_unif_cmp) {
    regPut(&c->usesU, to);
    emit(c, "u%u = (%s);", to, r);
  }
  return 1;
}
static void packed(C *c) { // VOP3P
  const char *n = NAME(c);
  const Inst *i = &c->now->i;
  unsigned dst = F_(0, 8), sel = F_(11, 3), selHi = F_(59, 2) | F_(14, 1) << 2, neg = F_(61, 3), negHi = F_(8, 3), clamp = F_(15, 1), code[3] = {instField(i, 32, 9), instField(i, 41, 9), instField(i, 50, 9)};
  int id = ++c->label;
  if (!strncmp(n, "v_fma_mix", 9)) {
    if (c->pass != PASS_REGS && (!modeKnown(c, 0x30) || (c->mode & 0x30))) refuse(c, "f32 denormals");
    int lo = !strcmp(n, "v_fma_mixlo_f16"), hi = !strcmp(n, "v_fma_mixhi_f16");
    if (c->pass != PASS_REGS && (lo || hi) && (!modeKnown(c, 12) || ((c->mode & 12) && (c->mode & 12) != 12))) refuse(c, "f16 rounding mode");
    const char *x[3];
    for (int k = 0; k < 3; k++) {
      uint32_t w;
      const char *s = src(c, code[k]);
      if (!(selHi >> k & 1)) {
        if (srcConst(c, code[k], &w) && !(w & 0x7f800000) && w & 0x7fffff) s = w >> 31 ? "0x80000000u" : "0u";
        if (negHi >> k & 1) s = tmp(c, "(%s & 0x7fffffffu)", s);
        if (neg >> k & 1) s = tmp(c, "(%s ^ 0x80000000u)", s);
        x[k] = tmp(c, "as_type<float>(%s)", s);
      } else {
        const char *u;
        if (code[k] >= 240 && code[k] <= 248) {
          uint32_t hc = (sel >> k & 1) ? 0u : halfConstants[code[k] - 240];
          if (negHi >> k & 1) hc &= 0x7fffu;
          if (neg >> k & 1) hc ^= 0x8000u;
          u = tmp(c, "ushort(0x%xu)", hc);
        } else {
          u = tmp(c, "ushort(%s%s)", s, sel >> k & 1 ? " >> 16" : "");
          if (negHi >> k & 1) u = tmp(c, "ushort(%s & 0x7fffu)", u);
          if (neg >> k & 1) u = tmp(c, "ushort(%s ^ 0x8000u)", u);
        }
        x[k] = tmp(c, "float(as_type<half>(%s))", u);
      }
    }
    const char *d = vop(c, dst);
    if (!lo && !hi) {
      const char *fm = tmp(c, "g_fma(%s, %s, %s)", x[0], x[1], x[2]);
      emitLane(c, "%s = as_type<uint>(%s);", d, clamp ? tmp(c, "g_sat(%s)", fm) : fm);
      return;
    }
    emitLane(c, "float r%d = g_fma(%s, %s, %s);", id, x[0], x[1], x[2]);
    const char *h = tmp(c, ((c->mode & 12) == 12 || c->compatRtz) ? "g_rtz(r%d)" : "half(r%d)", id);
    if (clamp) h = tmp(c, "g_sat(%s)", h);
    if (lo) emitLane(c, "%s = (%s & 0xffff0000u) | uint(as_type<ushort>(%s));", d, d, h);
    else emitLane(c, "%s = (%s & 0xffffu) | uint(as_type<ushort>(%s)) << 16;", d, d, h);
    return;
  }
  static const struct { const char *n; int k; const char *t, *near, *zero; } F[] = {
    {"v_pk_add_f16", 2, "half2", "a + b", "g_addz(a, b)"}, {"v_pk_mul_f16", 2, "half2", "a * b", "g_mulz(a, b)"}, {"v_pk_fma_f16", 3, "half2", "fma(a, b, c)", "g_fmaz(a, b, c)"},
    {"v_pk_min_f16", 2, "half2", "g_min(a, b)", "g_min(a, b)"}, {"v_pk_max_f16", 2, "half2", "g_max(a, b)", "g_max(a, b)"},
    {"v_pk_add_u16", 2, "ushort2", "ushort2(a + b)", 0}, {"v_pk_sub_i16", 2, "ushort2", "ushort2(a - b)", 0}, {"v_pk_add_i16", 2, "ushort2", "ushort2(a + b)", 0}, {"v_pk_sub_u16", 2, "ushort2", "ushort2(a - b)", 0},
    {"v_pk_mul_lo_u16", 2, "ushort2", "ushort2(a * b)", 0}, {"v_pk_lshlrev_b16", 2, "ushort2", "ushort2(b << (a & ushort2(15u)))", 0}, {"v_pk_lshrrev_b16", 2, "ushort2", "ushort2(b >> (a & ushort2(15u)))", 0},
    {"v_pk_min_u16", 2, "ushort2", "min(a, b)", 0}, {"v_pk_max_u16", 2, "ushort2", "max(a, b)", 0}, {"v_pk_min_i16", 2, "short2", "min(a, b)", 0}, {"v_pk_max_i16", 2, "short2", "max(a, b)", 0}};
  unsigned f = 0;
  while (f < sizeof F / sizeof *F && strcmp(F[f].n, n)) f++;
  if (f == sizeof F / sizeof *F) refuse(c, "not supported");
  int fl = F[f].t[0] == 'h';
  if (!fl && (neg || negHi || clamp)) refuse(c, "modifiers of an integer");
  if (fl && c->pass != PASS_REGS && (!modeKnown(c, 12) || ((c->mode & 12) && (c->mode & 12) != 12))) refuse(c, "f16 rounding mode");
  const char *s[3], *p[3] = {0};
  for (int k = 0; k < F[f].k; k++) {
    uint32_t w;
    // Inline constants: the float ones (240..248) are halves of f16 ops; an integer op takes the integer ones
    // (128..192: 0..64, 193..208: -1..-16) as their whole 32-bit value, and op_sel / op_sel_hi pick its halves
    // like a register's (src gives "0x%xu" of that dword: -1..-16 have the high half 0xffff). An f16 op with an
    // integer constant other than 0 stays refused.
    if (srcConst(c, code[k], &w) && code[k] != 255 && code[k] != 128) {
      if (!(code[k] >= 240 && code[k] <= 248) && !(!fl && code[k] >= 129 && code[k] <= 208)) refuse(c, "a constant of packed halves");
    }
    s[k] = src(c, code[k]);
    int lo_up = (sel >> k) & 1, hi_up = (selHi >> k) & 1;
    int n_lo = (neg >> k) & 1, n_hi = (negHi >> k) & 1;
    if (code[k] >= 240 && code[k] <= 248) {
      uint32_t lb = (lo_up ? 0u : halfConstants[code[k] - 240]) ^ (n_lo ? 0x8000u : 0u);
      uint32_t hb = (hi_up ? 0u : halfConstants[code[k] - 240]) ^ (n_hi ? 0x8000u : 0u);
      p[k] = tmp(c, "as_type<%s>(0x%xu)", F[f].t, lb | (hb << 16));
    } else if (!lo_up && hi_up) {
      uint32_t nm = (n_lo ? 0x00008000u : 0u) | (n_hi ? 0x80000000u : 0u);
      p[k] = nm ? tmp(c, "as_type<%s>(%s ^ 0x%xu)", F[f].t, vWrapAtom(c, s[k]), nm)
                : tmp(c, "as_type<%s>(%s)", F[f].t, s[k]);
    } else {
      const char *sw = (!lo_up && !hi_up) ? "xx" : (lo_up && hi_up) ? "yy" : "yx";
      if (n_lo || n_hi)
        p[k] = tmp(c, "as_type<%s>(as_type<ushort2>(%s).%s ^ ushort2(0x%xu, 0x%xu))", F[f].t, s[k], sw, n_lo ? 0x8000u : 0u, n_hi ? 0x8000u : 0u);
      else
        p[k] = tmp(c, "as_type<%s>(%s).%s", F[f].t, s[k], sw);
    }
  }
  const char *e = fl && (c->mode & 12) == 12 ? F[f].zero : F[f].near;
  size_t cap = strlen(e) + 32;
  for (int k = 0; k < F[f].k; k++) cap += strlen(p[k]);
  char *o = tmp(c, "%*s", (int)cap, ""), *q = o;
  for (const char *ch = e; *ch; ch++) {
    int word = ch > e && vIdChar(ch[-1]);
    int next = vIdChar(ch[1]) || ch[1] == '(';
    if (*ch >= 'a' && *ch <= 'c' && !word && !next && p[*ch - 'a']) q += sprintf(q, "%s", p[*ch - 'a']);
    else *q++ = *ch;
  }
  *q = 0;
  const char *res = clamp ? tmp(c, "g_sat(%s)", o) : o;
  emitLane(c, "%s = as_type<uint>(%s);", vop(c, dst), res);
}
static int carry(C *c) { // add and subtract with a mask for the carry
  static const struct { const char *n; int in, rev, sub; } F[] = {{"v_add_co_u32", 0, 0, 0}, {"v_sub_co_u32", 0, 0, 1}, {"v_subrev_co_u32", 0, 1, 1}, {"v_add_co_ci_u32", 1, 0, 0}, {"v_sub_co_ci_u32", 1, 0, 1}, {"v_subrev_co_ci_u32", 1, 1, 1}};
  unsigned f = 0;
  while (f < 6 && strcmp(F[f].n, NAME(c))) f++;
  if (f == 6) return 0;
  Row row = {NAME(c), F[f].in ? "uuum" : "uuu", ""};
  V v = {.r = &row, .n = F[f].in ? 3 : 2, .sdst = 1, .dstSel = 6};
  int id = ++c->label;
  read(c, &v);
  if (v.clamp) refuse(c, "clamp");
  const char *a = value(c, &v, 0, 'u'), *b = value(c, &v, 1, 'u'), *ci = F[f].in ? tmp(c, "uint(%s)", v.s[2].text) : "0u", *e = execMask(c);
  if (F[f].rev) { const char *t = a; a = b, b = t; }
  if (c->dual) {
    emit(c, "uint r%d[2]; bool t%d_[2];", id, id);
    emitDual(c, "uint a%d = %s, b%d = %s, c%d = %s; r%d[h_] = a%d %c b%d %c c%d; t%d_[h_] = %s && (%s);",
      id, a, id, b, id, ci, id, id, F[f].sub ? '-' : '+', id, F[f].sub ? '-' : '+', id,
      id, e, tmp(c, F[f].sub ? "b%d > a%d || (c%d != 0u && b%d == a%d)" : "r%d[h_] < a%d || (c%d != 0u && r%d[h_] == a%d)", id, id, id, id, id));
    write(c, &v, 'u', tmp(c, "r%d[h_]", id));
    wrM(c, v.sdst, tmp(c, "t%d_[h_]", id));
  } else {
    emit(c, "uint a%d = %s, b%d = %s, c%d = %s, r%d = a%d %c b%d %c c%d;", id, a, id, b, id, ci, id, id, F[f].sub ? '-' : '+', id, F[f].sub ? '-' : '+', id);
    emit(c, "bool t%d_ = %s && (%s);", id, e, tmp(c, F[f].sub ? "b%d > a%d || (c%d != 0u && b%d == a%d)" : "r%d < a%d || (c%d != 0u && r%d == a%d)", id, id, id, id, id));
    write(c, &v, 'u', tmp(c, "r%d", id));
    wrM(c, v.sdst, tmp(c, "t%d_", id));
  }
  return 1;
}
static void mad64(C *c) {
  Row row = {NAME(c), "UuuU", ""};
  V v = {.r = &row, .n = 3, .sdst = 1, .dstSel = 6};
  int id = ++c->label;
  read(c, &v);
  if (v.clamp || v.omod) refuse(c, "modifiers");
  const char *a = value(c, &v, 0, 'u'), *b = value(c, &v, 1, 'u'), *d = value(c, &v, 2, 'U'), *e = execMask(c);
  if (c->dual) {
    emit(c, "ulong r%d[2]; bool t%d_[2];", id, id);
    emitDual(c, "ulong p%d = ulong(%s) * ulong(%s); r%d[h_] = p%d + %s; t%d_[h_] = %s && r%d[h_] < p%d;", id, a, b, id, id, d, id, e, id, id);
    write(c, &v, 'U', tmp(c, "r%d[h_]", id));
    wrM(c, v.sdst, tmp(c, "t%d_[h_]", id));
  } else {
    emit(c, "ulong p%d = ulong(%s) * ulong(%s), r%d = p%d + %s;", id, a, b, id, id, d);
    emit(c, "bool t%d_ = %s && r%d < p%d;", id, e, id, id);
    write(c, &v, 'U', tmp(c, "r%d", id));
    wrM(c, v.sdst, tmp(c, "t%d_", id));
  }
}
static int movrel(C *c, const char *n) {
  int kind = !strcmp(n, "v_movreld_b32") ? 1 : !strcmp(n, "v_movrels_b32") ? 2
           : !strcmp(n, "v_movrelsd_b32") ? 3 : !strcmp(n, "v_movrelsd_2_b32") ? 4 : 0;
  if (!kind) return 0;
  const Inst *i = &c->now->i;
  if (i->form) refuse(c, "movrel form");
  unsigned dst = i->row->enc == E_VOP3 ? F_(0, 8) : F_(17, 8);
  unsigned s0 = i->row->enc == E_VOP3 ? instField(i, 32, 9) : F_(0, 9);
  const char *m0 = rdN(c, R_M0);
  if (c->pass == PASS_REGS) {
    (void)execMask(c); // emitLane asks for it in the later passes
    vop(c, dst);
    if (kind == 1) (void)src(c, s0);
    else { if (s0 < 256) refuse(c, "movrels non-vgpr"); vop(c, s0 - 256); }
    for (unsigned k = 0; k < 16 && dst + k < 256; k++) c->usesV[dst + k] = 1;
    if (kind >= 2 && s0 >= 256) for (unsigned k = 0; k < 16 && (s0 - 256) + k < 256; k++) c->usesV[(s0 - 256) + k] = 1;
    return 1;
  }
  unsigned maxv = dst;
  for (unsigned k = 0; k < 256; k++) if (c->usesV[k]) maxv = k;
  if (kind == 1) { // v[dst + m0] = src0
    const char *sv = src(c, s0);
    emitLane(c, "{ uint mv_ = %s; switch (%s & 0xffu) {", sv, m0);
    for (unsigned k = dst; k <= maxv; k++) if (c->usesV[k]) emitLane(c, "case %uu: %s = mv_; break;", k - dst, vop(c, k));
    emitLane(c, "default: break; } }");
  } else if (kind == 2) { // v[dst] = v[src0 + m0]
    if (s0 < 256) refuse(c, "movrels non-vgpr");
    unsigned sb = s0 - 256;
    emitLane(c, "{ uint mv_ = 0u; switch (%s & 0xffu) {", m0);
    for (unsigned k = sb; k <= maxv; k++) if (c->usesV[k]) emitLane(c, "case %uu: mv_ = %s; break;", k - sb, vop(c, k));
    emitLane(c, "default: break; } %s = mv_; }", vop(c, dst));
  } else { // v_movrelsd_b32 (dst+m0[7:0], src+m0[7:0]) / v_movrelsd_2_b32 (src+m0[9:0], dst+m0[25:16])
    if (s0 < 256) refuse(c, "movrelsd non-vgpr");
    unsigned sb = s0 - 256;
    const char *sidx = kind == 4 ? tmp(c, "(%s & 0x3ffu)", m0) : tmp(c, "(%s & 0xffu)", m0);
    const char *didx = kind == 4 ? tmp(c, "((%s >> 16) & 0x3ffu)", m0) : tmp(c, "(%s & 0xffu)", m0);
    emitLane(c, "{ uint mv_ = 0u; switch (%s) {", sidx);
    for (unsigned k = sb; k <= maxv; k++) if (c->usesV[k]) emitLane(c, "case %uu: mv_ = %s; break;", k - sb, vop(c, k));
    emitLane(c, "default: break; } switch (%s) {", didx);
    for (unsigned k = dst; k <= maxv; k++) if (c->usesV[k]) emitLane(c, "case %uu: %s = mv_; break;", k - dst, vop(c, k));
    emitLane(c, "default: break; } }");
  }
  return 1;
}
int lowerVector(C *c) {
  const char *n = NAME(c);
  int e = c->now->i.row->enc;
  if (e != E_VOP1 && e != E_VOP2 && e != E_VOPC && e != E_VOP3 && e != E_VOP3P) return 0;
  if (!strcmp(n, "v_nop")) { c->pureLane = 1; return 1; }
  if (e == E_VOP3P) { packed(c); c->pureLane = 1; return 1; }
  if (e == E_VOP3 && !strncmp(n, "v_interp", 8)) return 0;
  if (!strcmp(n, "v_mad_u64_u32")) { mad64(c); return 1; }
  if (movrel(c, n)) { c->pureLane = 1; return 1; }
  if (!strcmp(n, "v_swap_b32")) {
    const char *a = vop(c, F_(17, 8)), *b = src(c, F_(0, 9));
    if (c->now->i.form || F_(0, 9) < 256) refuse(c, "form");
    emitLane(c, "{ uint t_ = %s; %s = %s; %s = t_; }", a, a, b, b);
    c->pureLane = 1;
    return 1;
  }
  if (carry(c) || compare(c)) return 1;
  const Row *r = find(n);
  if (!r) return 0;
  arithmetic(c, r);
  return 1;
}
