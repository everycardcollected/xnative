// Scalar instructions. `lanes`: the operation has the width of a wave's mask, so its operands may be masks and stay masks.
#include "gpuc.h"
typedef struct { const char *name, *type, *expr, *scc; } Row; // type: result, operands; u i U L (64 bit)
static const Row rows[] = {
#include "scalar.inc"
};
static const char *typeName(char t) { return t == 'i' ? "int" : t == 'U' ? "ulong" : t == 'L' ? "long" : "uint"; }
static int sconstVal(C *c, unsigned code, uint32_t *v) {
  if (srcConst(c, code, v)) return 1;
  if (code < R_SCC && code != R_NULL && c->sconstOk[code]) { *v = c->sconst[code]; return 1; }
  return 0;
}
static uint32_t rev32(uint32_t x) {
  x = ((x & 0x55555555u) << 1) | ((x >> 1) & 0x55555555u);
  x = ((x & 0x33333333u) << 2) | ((x >> 2) & 0x33333333u);
  x = ((x & 0x0f0f0f0fu) << 4) | ((x >> 4) & 0x0f0f0f0fu);
  x = ((x & 0x00ff00ffu) << 8) | ((x >> 8) & 0x00ff00ffu);
  return (x << 16) | (x >> 16);
}
static int wantN(const C *c, unsigned r) {
  if (c->pass == PASS_REGS || c->whole || r >= R_SCC || r == R_NULL) return 1;
  return regHas(&c->wantNum, r) || (c->wave64 && r + 1 < R_SCC && regHas(&c->wantNum, r + 1));
}
static int wantM(const C *c, unsigned r) {
  if (c->pass == PASS_REGS || c->whole || r >= R_SCC || r == R_NULL) return 1;
  return regHas(&c->wantMask, r) || (c->wave64 && r + 1 < R_SCC && regHas(&c->wantMask, r + 1));
}
static int isIdChar(char ch) {
  return ch == '_' || (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9');
}
static const char *wrapAtom(C *c, const char *s) {
  // Atomic identifiers, hex literals, function calls (no top-level spaces/operators) need no outer parens.
  int depth = 0, need = 0;
  for (const char *p = s; *p; p++) {
    if (*p == '(' || *p == '[') depth++;
    else if (*p == ')' || *p == ']') depth--;
    else if (depth == 0 && !isIdChar(*p) && *p != '<' && *p != '>') { need = 1; break; }
  }
  if (!need && s[0] == '(') {
    // Check if outer parens wrap the whole string (not a C cast like "(uint)scc")
    depth = 0;
    for (const char *p = s; *p; p++) {
      if (*p == '(') depth++;
      else if (*p == ')') { depth--; if (depth == 0 && p[1] != 0) { need = 1; break; } }
    }
  }
  return need ? tmp(c, "(%s)", s) : s;
}
static const char *scalarSubst(C *c, const char *expr, const char *va, const char *vb, const char *vd) {
  int cnt[4] = {0};
  for (const char *p = expr; *p; p++) {
    int prev = p > expr && isIdChar(p[-1]);
    int next = isIdChar(p[1]) || p[1] == '(';
    if (!prev && !next && (*p == 'a' || *p == 'b' || *p == 'd')) cnt[*p - 'a']++;
  }
  if (cnt[0] > 1 || cnt[1] > 1 || cnt[3] > 1) return NULL;
  size_t cap = strlen(expr) + (va ? strlen(va) : 0) + (vb ? strlen(vb) : 0) + (vd ? strlen(vd) : 0) + 32;
  char *out = tmp(c, "%*s", (int)cap, ""), *q = out;
  for (const char *p = expr; *p; p++) {
    int prev = p > expr && isIdChar(p[-1]);
    int next = isIdChar(p[1]) || p[1] == '(';
    if (!prev && !next && *p == 'a' && va) q += sprintf(q, "%s", va);
    else if (!prev && !next && *p == 'b' && vb) q += sprintf(q, "%s", vb);
    else if (!prev && !next && *p == 'd' && vd) q += sprintf(q, "%s", vd);
    else *q++ = *p;
  }
  *q = 0;
  return out;
}
static const char *scalarTyped(C *c, char t, const char *x) {
  if (t == 'u' || t == 'U') return wrapAtom(c, x);
  return tmp(c, "as_type<%s>(%s)", typeName(t), x);
}
static int table(C *c) {
  const Row *r = 0;
  for (unsigned k = 0; k < sizeof rows / sizeof *rows; k++) if (!strcmp(rows[k].name, NAME(c))) { r = &rows[k]; break; }
  if (!r) return 0;
  int e = c->now->i.row->enc, sopk = e == E_SOPK, uses = r->expr && strstr(r->expr, "d ") == r->expr;
  unsigned dst = F_(16, 7), n = (unsigned)strlen(r->type) - 1, code[2];
  code[0] = sopk ? dst : F_(0, 8), code[1] = e == E_SOP2 ? F_(8, 8) : e == E_SOPC ? F_(8, 8) : 0;
  int wideOut = r->type[0] == 'U' || r->type[0] == 'L';
  if (c->pass == PASS_TEXT) {
    if (!r->expr && !sccLive(c)) { wrScc(c, ""); return 1; }
    if (r->expr && !wideOut && dst != R_NULL && !liveAfter(c, dst) && (!r->scc || !sccLive(c)) &&
        !(c->wave64 && c->kind[dst ^ 1] == KIND_M && liveAfter(c, dst ^ 1))) {
      c->sconstOk[dst] = 0; c->version[dst] = ++c->versions;
      if (r->scc) wrScc(c, "");
      return 1;
    }
  }
  uint32_t ca = 0, cb = 0, cd = 0, cres = 0;
  int hasA = n >= 1 && !sopk && sconstVal(c, code[0], &ca);
  int hasB = n >= 2 && (sopk ? (cb = (uint32_t)(r->type[2] == 'u' ? (F_(0, 16) & 0xffff) : (int32_t)(int16_t)F_(0, 16)), 1) : sconstVal(c, code[1], &cb));
  int hasD = uses && sconstVal(c, dst, &cd);
  int cok = 0;
  if (r->expr && dst < R_SCC && dst != R_NULL && !wideOut) {
    if (!strcmp(r->name, "s_brev_b32") && hasA) cres = rev32(ca), cok = 1;
    else if (!strcmp(r->name, "s_lshl_b32") && hasA && hasB) cres = ca << (cb & 31u), cok = 1;
    else if (!strcmp(r->name, "s_lshr_b32") && hasA && hasB) cres = ca >> (cb & 31u), cok = 1;
    else if (!strcmp(r->name, "s_ashr_i32") && hasA && hasB) cres = (uint32_t)((int32_t)ca >> (cb & 31u)), cok = 1;
    else if ((!strcmp(r->name, "s_add_u32") || !strcmp(r->name, "s_add_i32")) && hasA && hasB) cres = ca + cb, cok = 1;
    else if ((!strcmp(r->name, "s_sub_u32") || !strcmp(r->name, "s_sub_i32")) && ((hasA && hasB) || (!sopk && code[0] == code[1] && code[0] < R_SCC))) cres = (hasA && hasB) ? ca - cb : 0u, cok = 1;
    else if (!strcmp(r->name, "s_bfm_b32") && hasA && hasB) cres = ((1u << (ca & 31u)) - 1u) << (cb & 31u), cok = 1;
    else if (!strcmp(r->name, "s_bitset0_b32") && hasA && hasD) cres = cd & ~(1u << (ca & 31u)), cok = 1;
    else if (!strcmp(r->name, "s_bitset1_b32") && hasA && hasD) cres = cd | (1u << (ca & 31u)), cok = 1;
    else if (!strcmp(r->name, "s_pack_ll_b32_b16") && hasA && hasB) cres = (ca & 0xffffu) | (cb << 16), cok = 1;
    else if (!strcmp(r->name, "s_pack_lh_b32_b16") && hasA && hasB) cres = (ca & 0xffffu) | (cb & 0xffff0000u), cok = 1;
    else if (!strcmp(r->name, "s_pack_hh_b32_b16") && hasA && hasB) cres = (ca >> 16) | (cb & 0xffff0000u), cok = 1;
    else if (!strcmp(r->name, "s_addk_i32") && hasD && hasB) cres = cd + cb, cok = 1;
    else if (!strcmp(r->name, "s_mulk_i32") && hasD && hasB) cres = cd * cb, cok = 1;
    else if (!strcmp(r->name, "s_mul_i32") && hasA && hasB) cres = ca * cb, cok = 1;
    else if (!strcmp(r->name, "s_lshl1_add_u32") && hasA && hasB) cres = (ca << 1) + cb, cok = 1;
    else if (!strcmp(r->name, "s_lshl2_add_u32") && hasA && hasB) cres = (ca << 2) + cb, cok = 1;
    else if (!strcmp(r->name, "s_lshl3_add_u32") && hasA && hasB) cres = (ca << 3) + cb, cok = 1;
    else if (!strcmp(r->name, "s_lshl4_add_u32") && hasA && hasB) cres = (ca << 4) + cb, cok = 1;
    else if (!strcmp(r->name, "s_bfe_u32") && hasA && hasB) {
      uint32_t sh = cb & 31u, wd = (cb >> 16) & 127u;
      cres = wd == 0u ? 0u : wd >= 32u ? (ca >> sh) : ((ca >> sh) & ((1u << wd) - 1u));
      cok = 1;
    }
  }
  if (c->pass == PASS_TEXT && cok && (!r->scc || !sccLive(c))) {
    wrN(c, dst, tmp(c, "0x%xu", cres));
    c->sconst[dst] = cres; c->sconstOk[dst] = 1;
    if (r->scc) wrScc(c, "");
    return 1;
  }
  const char *x[2] = {0};
  for (unsigned k = 0; k < n; k++) {
    char t = r->type[1 + k];
    if (sopk && k == 1) { int v = (int16_t)F_(0, 16); if (t == 'u') v &= 0xffff; x[1] = tmp(c, "0x%xu", (uint32_t)v); }
    else x[k] = t == 'U' || t == 'L' ? src64(c, code[k]) : src(c, code[k]);
  }
  int carry = (r->expr && strstr(r->expr, "scc")) != 0;
  if (carry) rdScc(c);
  int old = uses ? (rdN(c, dst), 1) : 0;
  // Compact single-line emission for compare-only or dead-SCC 32-bit scalar ALU ops.
  if (c->pass == PASS_TEXT && !wideOut) {
    if (!strcmp(r->name, "s_bfe_u32") && hasB && (!r->scc || !sccLive(c))) {
      uint32_t sh = cb & 31u, wd = (cb >> 16) & 127u;
      const char *va = scalarTyped(c, 'u', x[0]);
      const char *re = wd == 0u ? "0u"
        : sh + wd >= 32u ? (sh ? tmp(c, "(%s >> %uu)", va, sh) : va)
        : sh == 0u ? tmp(c, "(%s & 0x%xu)", va, (1u << wd) - 1u)
        : tmp(c, "extract_bits(%s, %uu, %uu)", va, sh, wd);
      wrN(c, dst, re);
      if (r->scc) wrScc(c, "");
      return 1;
    }
    if (!strcmp(r->name, "s_bfe_i32") && hasB && (!r->scc || !sccLive(c))) {
      uint32_t sh = cb & 31u, wd = (cb >> 16) & 127u;
      const char *va = scalarTyped(c, 'i', x[0]);
      const char *re = wd == 0u ? "0u"
        : sh + wd >= 32u ? (sh ? tmp(c, "uint(%s >> %uu)", va, sh) : wrapAtom(c, x[0]))
        : tmp(c, "uint(extract_bits(%s, %uu, %uu))", va, sh, wd);
      wrN(c, dst, re);
      if (r->scc) wrScc(c, "");
      return 1;
    }
    const char *va = n >= 1 ? scalarTyped(c, r->type[1], x[0]) : NULL;
    const char *vb = n >= 2 ? scalarTyped(c, r->type[2], x[1]) : NULL;
    const char *vd = old ? tmp(c, "s%u", dst) : NULL;
    if (!r->expr && r->scc) {
      const char *se = scalarSubst(c, r->scc, va, vb, vd);
      if (se) { wrScc(c, se); return 1; }
    } else if (r->expr && (!r->scc || !sccLive(c))) {
      const char *re = scalarSubst(c, r->expr, va, vb, vd);
      if (re) {
        const char *res = r->type[0] == 'i' ? tmp(c, "uint(%s)", re) : re;
        wrN(c, dst, res);
        if (cok) { c->sconst[dst] = cres; c->sconstOk[dst] = 1; }
        if (r->scc) wrScc(c, "");
        return 1;
      }
    }
  }
  emit(c, "{ // %s", r->name);
  for (unsigned k = 0; k < n; k++) emit(c, "%s %c = as_type<%s>(%s);", typeName(r->type[1 + k]), "ab"[k], typeName(r->type[1 + k]), x[k]);
  if (old) emit(c, "uint d = s%u;", dst);
  emit(c, "(void)a;");
  if (r->expr) emit(c, "%s r = %s; %s = as_type<%s>(r);", typeName(r->type[0]), r->expr, wideOut ? "_tU" : "_tu", wideOut ? "ulong" : "uint");
  if (r->scc && sccLive(c)) emit(c, "scc_ = %s;", r->scc);
  emit(c, "}");
  if (r->scc) wrScc(c, "scc_");
  if (r->expr) {
    if (wideOut) wrN(c, dst, "uint(_tU)"), wrN(c, dst + 1, "uint(_tU >> 32)");
    else { wrN(c, dst, "_tu"); if (cok) { c->sconst[dst] = cres; c->sconstOk[dst] = 1; } }
  }
  return 1;
}
static int holdsMask(C *c, unsigned k) { return k < R_SCC && k != R_NULL && c->pass != PASS_REGS && (c->kind[k] == KIND_M || c->kind[k] == KIND_BOTH); }
static void both(C *c, unsigned dst, const char *m, const char *n, const char *n1) { // a value known in both forms
  wrM(c, dst, m);
  markS(c, dst);
  emit(c, "s%u = %s;", dst, n);
  if (c->wave64) markS(c, dst + 1), emit(c, "s%u = %s;", dst + 1, n1), c->kind[dst + 1] = KIND_BOTH;
  c->kind[dst] = KIND_BOTH;
}
static void moveNumber(C *c, unsigned dst, unsigned s, int wide) {
  if (!wide) {
    if (c->pass == PASS_TEXT && s == dst && dst < R_SCC && dst != R_NULL && c->kind[dst] != KIND_M) return;
    const char *a = src(c, s);
    wrN(c, dst, a);
    return;
  }
  if (s < R_SCC && s != R_NULL) {
    if (c->pass == PASS_TEXT && s == dst && c->kind[dst] != KIND_M && c->kind[dst + 1] != KIND_M) return;
    const char *a = rdN(c, s), *b = rdN(c, s + 1);
    if (dst != s + 1) { wrN(c, dst, a); wrN(c, dst + 1, b); }
    else { emit(c, "_tm = %s;", b); wrN(c, dst, a); wrN(c, dst + 1, "_tm"); }
    return;
  }
  const char *a = src64(c, s);
  wrN(c, dst, tmp(c, "uint(%s)", a)), wrN(c, dst + 1, tmp(c, "uint(%s >> 32)", a));
}
static void mov1(C *c, unsigned dst, unsigned s, int wide);
static int isFull(const C *c, unsigned s) { return s == 193 || (s < R_SCC && c->full[s]); }
static void mov(C *c, unsigned dst, unsigned s, int wide) {
  if (c->pass == PASS_TEXT && dst != R_EXEC && dst != R_NULL && !liveAfter(c, dst) && (!wide || !liveAfter(c, dst + 1)) &&
      !(c->wave64 && !wide && c->kind[dst ^ 1] == KIND_M && liveAfter(c, dst ^ 1))) {
    c->full[dst] = 0; c->sconstOk[dst] = 0; c->version[dst] = ++c->versions;
    if (wide) { c->full[dst + 1] = 0; c->sconstOk[dst + 1] = 0; c->version[dst + 1] = ++c->versions; }
    return;
  }
  int f = wide == c->wave64 && isFull(c, s);
  uint32_t cv = 0, cv1 = 0;
  int cok = 0;
  if (!wide && dst < R_SCC && dst != R_NULL) {
    if (srcConst(c, s, &cv)) cok = 1;
    else if (s < R_SCC && s != R_NULL && c->sconstOk[s]) { cv = c->sconst[s]; cok = 1; }
  } else if (wide && dst + 1 < R_SCC && dst != R_NULL && !(dst & 1)) {
    if (s == 128) { cv = 0; cv1 = 0; cok = 1; }
    else if (s == 193) { cv = ~0u; cv1 = ~0u; cok = 1; }
    else if (s == 255) { cv = c->now->i.literal; cv1 = 0; cok = 1; }
    else if (!(s >= 240 && s <= 248) && srcConst(c, s, &cv)) { cv1 = (int32_t)cv < 0 ? ~0u : 0u; cok = 1; }
    else if (s + 1 < R_SCC && s != R_NULL && !(s & 1) && c->sconstOk[s] && c->sconstOk[s + 1]) {
      cv = c->sconst[s]; cv1 = c->sconst[s + 1]; cok = 1;
    }
  }
  mov1(c, dst, s, wide);
  if (f && dst < R_SCC) c->full[dst] = 1;
  if (cok) {
    c->sconst[dst] = cv; c->sconstOk[dst] = 1;
    if (wide) { c->sconst[dst + 1] = cv1; c->sconstOk[dst + 1] = 1; }
  }
}
static void mov1(C *c, unsigned dst, unsigned s, int wide) {
  int lanes = wide == c->wave64;
  if (lanes && dst != R_NULL && !(wide && dst & 1) && maskConst(c, s) && dst < R_SCC) {
    int wm = wantM(c, dst), wn = wantN(c, dst);
    if (!wm) { moveNumber(c, dst, s, wide); return; }
    if (!wn) { wrM(c, dst, s == 128 ? "false" : "true"); return; }
    both(c, dst, s == 128 ? "false" : "true", s == 128 ? "0u" : "~0u", s == 128 ? "0u" : "~0u");
    return;
  }
  if (lanes && holdsMask(c, s)) {
    int b = c->kind[s] == KIND_BOTH && wantN(c, dst);
    const char *m = rdM(c, s);
    if (b) { markS(c, s); if (c->wave64) markS(c, s + 1); both(c, dst, m, tmp(c, "s%u", s), tmp(c, "s%u", s + 1)); }
    else wrM(c, dst, m);
    return;
  }
  if (lanes && s < R_SCC) { // uses as the mask forms have them
    if (c->pass == PASS_REGS) rdN(c, s);
  }
  moveNumber(c, dst, s, wide);
}
// and, or, xor and their kin; not; with EXEC read and written by the saveexec forms
static const char *logic(const char *op, const char *a, const char *b, int mask, C *c) {
  const char *n = mask ? "!" : "~";
  const char *o = mask ? (strstr(op, "and") ? "&&" : strstr(op, "xor") || strstr(op, "xnor") ? "!=" : "||") : (strstr(op, "and") ? "&" : strstr(op, "xor") || strstr(op, "xnor") ? "^" : "|");
  if (!strcmp(op, "nor")) o = mask ? "||" : "|";
  if (!strcmp(op, "xnor")) return tmp(c, mask ? "(%s == %s)" : "~(%s ^ %s)", a, b);
  if (!strcmp(op, "nand") || !strcmp(op, "nor")) return tmp(c, "%s(%s %s %s)", n, a, o, b);
  if (!strcmp(op, "andn2") || !strcmp(op, "orn2")) return tmp(c, "(%s %s %s(%s))", a, op[0] == 'a' ? (mask ? "&&" : "&") : (mask ? "||" : "|"), n, b);
  if (!strcmp(op, "andn1") || !strcmp(op, "orn1")) return tmp(c, "(%s(%s) %s %s)", n, a, op[0] == 'a' ? (mask ? "&&" : "&") : (mask ? "||" : "|"), b);
  return tmp(c, "(%s %s %s)", a, o, b);
}
static int maskForm(C *c, unsigned a, unsigned b, int lanes) {
  if (!lanes || c->pass == PASS_REGS) return 0;
  int ma = a < R_SCC && isMask(c, a), mb = b < R_SCC && isMask(c, b);
  return c->lossy ? (ma && (holdsMask(c, b) || maskConst(c, b))) || (mb && (holdsMask(c, a) || maskConst(c, a))) : ma || mb;
}
static int logical(C *c) {
  const char *n = NAME(c);
  char op[16];
  unsigned wide;
  int exec = 0, wrexec = 0;
  if (sscanf(n, "s_%15[a-z0-9]_saveexec_b%u", op, &wide) == 2) exec = 1;
  else if (sscanf(n, "s_%15[a-z0-9]_wrexec_b%u", op, &wide) == 2) exec = wrexec = 1;
  else if (sscanf(n, "s_%15[a-z0-9]_b%u", op, &wide) != 2) return 0;
  static const char *known[] = {"and", "or", "xor", "andn2", "orn2", "nand", "nor", "xnor", "andn1", "orn1"};
  int k = 0;
  while (k < 10 && strcmp(known[k], op)) k++;
  if (k == 10 || (!exec && k > 7)) return 0;
  int w = wide == 64, lanes = w == c->wave64;
  unsigned dst = F_(16, 7), a = exec ? F_(0, 8) : F_(0, 8), b = exec ? R_EXEC : F_(8, 8), to = exec ? R_EXEC : dst;
  if (exec && !w && c->wave64) refuse(c, "32 bits of EXEC in a wave of 64");
  int fa = lanes && isFull(c, a), fb = lanes && isFull(c, b), f = !strcmp(op, "and") ? fa && fb : !strcmp(op, "or") ? fa || fb : 0, fe = lanes && c->full[R_EXEC];
  if (maskForm(c, a, b, lanes)) {
    const char *ma = srcM(c, a), *mb = srcM(c, b);
    if (c->pass == PASS_TEXT && !exec && !wrexec && !sccLive(c)) {
      if (to != R_NULL && !liveAfter(c, to) && (!c->wave64 || !liveAfter(c, to + 1))) {
        c->full[to] = 0; c->sconstOk[to] = 0; c->version[to] = ++c->versions;
        if (c->wave64) { c->full[to + 1] = 0; c->sconstOk[to + 1] = 0; c->version[to + 1] = ++c->versions; }
        wrScc(c, "");
        return 1;
      }
      wrM(c, to, logic(op, ma, mb, 1, c));
      c->full[to] = (uint8_t)f;
      wrScc(c, "");
      return 1;
    }
    if (c->dual) emitDual(c, "_tb2[h_] = %s;", logic(op, ma, mb, 1, c));
    else emit(c, "_tb = %s;", logic(op, ma, mb, 1, c));
    if (exec && !wrexec) {
      const char *em = c->dual ? "m126[h_]" : "m126";
      markM(c, R_EXEC);
      if (c->kind[R_EXEC] == KIND_BOTH && wantN(c, dst)) {
        markS(c, R_EXEC);
        if (c->wave64) markS(c, R_EXEC + 1);
        both(c, dst, em, "s126", "s127");
      } else wrM(c, dst, em);
    }
    const char *tv = c->dual ? "_tb2[h_]" : "_tb";
    wrM(c, to, tv);
    if (wrexec) wrM(c, dst, tv);
    c->full[to] = (uint8_t)f;
    if (exec && !wrexec && dst < R_SCC) c->full[dst] = (uint8_t)fe;
    int uniRes = (c->pass == PASS_TEXT && !c->whole && !c->tg64 && c->hasUniform &&
                  (a == 128u || a == 193u || (a < R_SCC && a != R_NULL && c->uniMask[a])) &&
                  (b == 128u || b == 193u || (b < R_SCC && b != R_NULL && c->uniMask[b])));
    const uint32_t loopAt = c->block[c->cur].laneLoopAt;
    if (loopAt && c->now == &c->op[loopAt] && c->pass == PASS_TEXT) wrScc(c, "_tb");   // each lane for itself (flow.c computeLaneExecBranches)
    else if (sccLive(c)) wrScc(c, uniRes ? (c->dual ? "_tb2[0]" : "_tb") : anyOf(c, c->dual ? "_tb2" : "_tb")); else wrScc(c, "");
    return 1;
  }
  const char *x = w ? src64(c, a) : src(c, a), *y = w ? src64(c, b) : src(c, b);
  uint32_t ca = 0, cb = 0, cres = 0;
  int hasA = !w && !exec && to < R_SCC && to != R_NULL && sconstVal(c, a, &ca);
  int hasB = !w && !exec && to < R_SCC && to != R_NULL && sconstVal(c, b, &cb);
  int cok = hasA && hasB;
  if (cok) {
    if (!strcmp(op, "and")) cres = ca & cb;
    else if (!strcmp(op, "or")) cres = ca | cb;
    else if (!strcmp(op, "xor")) cres = ca ^ cb;
    else if (!strcmp(op, "andn2")) cres = ca & ~cb;
    else if (!strcmp(op, "orn2")) cres = ca | ~cb;
    else if (!strcmp(op, "nand")) cres = ~(ca & cb);
    else if (!strcmp(op, "nor")) cres = ~(ca | cb);
    else if (!strcmp(op, "xnor")) cres = ~(ca ^ cb);
    else cok = 0;
  } else if (!w && !exec && to < R_SCC && to != R_NULL) {
    if (!strcmp(op, "xor") && a == b && a < R_SCC) { cres = 0u; cok = 1; }
    else if (!strcmp(op, "and") && ((hasA && ca == 0u) || (hasB && cb == 0u))) { cres = 0u; cok = 1; }
    else if (!strcmp(op, "or") && ((hasA && ca == ~0u) || (hasB && cb == ~0u))) { cres = ~0u; cok = 1; }
  }
  if (c->pass == PASS_TEXT && !w && !exec && !wrexec && !sccLive(c)) {
    if (to != R_NULL && !liveAfter(c, to) && !(c->wave64 && c->kind[to ^ 1] == KIND_M && liveAfter(c, to ^ 1))) {
      c->sconstOk[to] = 0; c->version[to] = ++c->versions;
      wrScc(c, "");
      return 1;
    }
    if (cok) {
      wrN(c, to, tmp(c, "0x%xu", cres));
      c->sconst[to] = cres; c->sconstOk[to] = 1;
    } else {
      wrN(c, to, logic(op, x, y, 0, c));
    }
    wrScc(c, "");
    c->full[to] = (uint8_t)f;
    return 1;
  }
  const char *tv = w ? "_tU" : "_tu";
  emit(c, "%s = %s;", tv, logic(op, x, y, 0, c));
  if (exec && !wrexec) mov(c, dst, R_EXEC, w);
  for (int part = 0; part < 1 + wrexec; part++) {
    unsigned t = part ? dst : to;
    if (w) wrN(c, t, "uint(_tU)"), wrN(c, t + 1, "uint(_tU >> 32)");
    else { wrN(c, t, "_tu"); if (!part && cok) { c->sconst[t] = cres; c->sconstOk[t] = 1; } }
  }
  wrScc(c, w ? "_tU != 0" : "_tu != 0");
  c->full[to] = (uint8_t)f;
  if (exec && !wrexec && dst < R_SCC) c->full[dst] = (uint8_t)fe;
  return 1;
}
static int more(C *c) {
  const char *n = NAME(c);
  unsigned dst = F_(16, 7), a = F_(0, 8);
  int w = !strcmp(n + strlen(n) - 2, "64");
  if (!strcmp(n, "s_mov_b32") || !strcmp(n, "s_mov_b64")) { mov(c, dst, a, w); return 1; }
  if (!strcmp(n, "s_movk_i32")) {
    if (c->pass == PASS_TEXT && dst != R_NULL && !liveAfter(c, dst) &&
        !(c->wave64 && c->kind[dst ^ 1] == KIND_M && liveAfter(c, dst ^ 1))) {
      c->sconstOk[dst] = 0; c->version[dst] = ++c->versions;
      return 1;
    }
    uint32_t v = (uint32_t)(int32_t)(int16_t)F_(0, 16);
    wrN(c, dst, tmp(c, "0x%xu", v));
    if (dst < R_SCC && dst != R_NULL) { c->sconst[dst] = v; c->sconstOk[dst] = 1; }
    return 1;
  }
  if (!strcmp(n, "s_not_b32") || !strcmp(n, "s_not_b64")) {
    if (w == c->wave64 && a < R_SCC && isMask(c, a)) {
      const char *m = srcM(c, a);
      if (c->pass == PASS_TEXT && !sccLive(c)) { wrM(c, dst, tmp(c, "!%s", m)); wrScc(c, ""); return 1; }
      if (c->dual) emitDual(c, "_tb2[h_] = !%s;", m);
      else emit(c, "_tb = !%s;", m);
      wrM(c, dst, c->dual ? "_tb2[h_]" : "_tb");
      int uniRes = (c->pass == PASS_TEXT && !c->whole && !c->tg64 && c->hasUniform &&
                    (a == 128u || a == 193u || (a < R_SCC && a != R_NULL && c->uniMask[a])));
      wrScc(c, sccLive(c) ? (uniRes ? (c->dual ? "_tb2[0]" : "_tb") : anyOf(c, c->dual ? "_tb2" : "_tb")) : "");
      return 1;
    }
    uint32_t ca = 0;
    int cok = !w && dst < R_SCC && dst != R_NULL && sconstVal(c, a, &ca);
    const char *x = w ? src64(c, a) : src(c, a);
    if (c->pass == PASS_TEXT && !w && !sccLive(c)) {
      if (cok) { wrN(c, dst, tmp(c, "0x%xu", ~ca)); c->sconst[dst] = ~ca; c->sconstOk[dst] = 1; }
      else wrN(c, dst, tmp(c, "~%s", x));
      wrScc(c, "");
      return 1;
    }
    emit(c, "%s = ~%s;", w ? "_tU" : "_tu", x);
    if (w) wrN(c, dst, "uint(_tU)"), wrN(c, dst + 1, "uint(_tU >> 32)");
    else { wrN(c, dst, "_tu"); if (cok) { c->sconst[dst] = ~ca; c->sconstOk[dst] = 1; } }
    wrScc(c, w ? "_tU != 0" : "_tu != 0");
    return 1;
  }
  if (!strncmp(n, "s_cselect_b", 11)) {
    unsigned b = F_(8, 8);
    const char *s = rdScc(c);
    int ma = holdsMask(c, a) || maskConst(c, a), mb = holdsMask(c, b) || maskConst(c, b);
    if (w == c->wave64 && c->pass != PASS_REGS && !(w && dst & 1) && ((ma && mb) || maskForm(c, a, b, 1))) {
      const char *x = srcM(c, a), *y = srcM(c, b);
      int numbers = wantN(c, dst) && !(a < R_SCC && isMask(c, a)) && !(b < R_SCC && isMask(c, b)), k = 0;
      if (numbers) { // known as numbers too: keep both
        const char *p = w ? src64(c, a) : src(c, a), *q = w ? src64(c, b) : src(c, b);
        emit(c, "%s = %s ? %s : %s;", w ? "_tU" : "_tu", s, p, q), k = 1;
      }
      const char *m = tmp(c, "(%s ? %s : %s)", s, x, y);
      if (k) both(c, dst, m, w ? "uint(_tU)" : "_tu", w ? "uint(_tU >> 32)" : "0u"); else wrM(c, dst, m);
      return 1;
    }
    const char *x = w ? src64(c, a) : src(c, a), *y = w ? src64(c, b) : src(c, b);
    if (c->pass == PASS_TEXT && !w) { wrN(c, dst, tmp(c, "%s ? %s : %s", s, x, y)); return 1; }
    emit(c, "%s = %s ? %s : %s;", w ? "_tU" : "_tu", s, x, y);
    if (w) wrN(c, dst, "uint(_tU)"), wrN(c, dst + 1, "uint(_tU >> 32)"); else wrN(c, dst, "_tu");
    return 1;
  }
  if (!strncmp(n, "s_wqm_b", 7)) { // every lane of a quad with one lane in it
    if (w == c->wave64 && a < R_SCC && isMask(c, a) &&
        (c->p->stage == GPU_PIXEL || c->p->stage == GPU_COMPUTE || c->p->stage == GPU_MESH)) {
      const char *m = srcM(c, a);
      int f = isFull(c, a);
      c->crossLane = 1;
      const char *fn = c->p->stage == GPU_PIXEL ? "quad_any" : "g_quad_any";
      if (c->dual) emitDual(c, "_tb2[h_] = %s(%s);", fn, m);
      else emit(c, "_tb = %s(%s);", fn, m);
      wrM(c, dst, c->dual ? "_tb2[h_]" : "_tb");
      c->full[dst] = (uint8_t)f;
      int uniWqm = (c->pass == PASS_TEXT && !c->whole && !c->tg64 && c->hasUniform &&
                    ((c->p->stage == GPU_PIXEL && a < R_SCC && a != R_NULL && (c->entryExec[a] || c->allAct[a])) ||
                     (a == 128u || a == 193u || (a < R_SCC && a != R_NULL && c->uniMask[a]))));
      wrScc(c, sccLive(c) ? (uniWqm ? (c->dual ? "_tb2[0]" : "_tb") : anyOf(c, c->dual ? "_tb2" : "_tb")) : "");
      return 1;
    }
    const char *x = w ? src64(c, a) : src(c, a);
    emit(c, "%s = g_wqm(%s);", w ? "_tU" : "_tu", x);
    if (w) wrN(c, dst, "uint(_tU)"), wrN(c, dst + 1, "uint(_tU >> 32)"); else wrN(c, dst, "_tu");
    wrScc(c, w ? "_tU != 0" : "_tu != 0");
    if (w == c->wave64 && isFull(c, a)) c->full[dst] = 1;
    return 1;
  }
  if (!strcmp(n, "s_setreg_imm32_b32")) {
    unsigned f = F_(0, 16);
    if ((f & 63) == 20 || (f & 63) == 21) return 1; // FLAT_SCRATCH: no instruction that uses it is compiled
    if ((f & 63) != 1) refuse(c, "hardware register %u", f & 63);
    setMode(c, c->now->i.literal, f >> 6 & 31, (f >> 11) + 1);
    return 1;
  }
  if (!strcmp(n, "s_round_mode")) { setMode(c, F_(0, 4), 0, 4); return 1; }
  if (!strcmp(n, "s_denorm_mode")) { setMode(c, F_(0, 4), 4, 4); return 1; }
  static const char *nothing[] = {"s_nop", "s_inst_prefetch", "s_endpgm", "s_clause", "s_waitcnt_depctr", "s_code_end", "s_sleep", "s_ttracedata"};
  for (unsigned k = 0; k < sizeof nothing / sizeof *nothing; k++) if (!strcmp(n, nothing[k])) return 1;
  return 0;
}
// The program has no address the title could know: s_getpc gives CODE_HIGH (bits 40 to 47, which no title address has) and the offset in the program,
// and a read through such an address is one of the program's own words.
static int program(C *c) {
  if (strcmp(NAME(c), "s_getpc_b64")) return 0;
  unsigned dst = F_(16, 7);
  if (!c->now->farGetpc) c->usesCode = 1;
  wrN(c, dst, tmp(c, "0x%xu", (c->now->at + 1) * 4)), wrN(c, dst + 1, "0xc500u");
  return 1;
}
int lowerScalar(C *c) {
  if (c->now->i.row->enc > E_SOPP) return 0;
  if (program(c)) return 1;
  return table(c) || logical(c) || more(c);
}
