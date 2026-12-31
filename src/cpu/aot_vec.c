/* SSE/AVX/AVX2/FMA lowering onto NEON, relying on FPCR.{NEP,AH} for x86 scalar-merge, NaN and MIN/MAX rules. */
#include "aot_int.h"
#include <string.h>
#define A (&c->as)

static int nvt(comp *c) {
    int v = VT0 + c->vt++;
    if (v > 31) { c->bad = true; return 31; }
    return v;
}
static int hi_off(int r) { return CTX(v) + (16 + r) * 16; }
static int hi_src(comp *c, int r) {
    if (r < HI_PINNED) return 16 + r;
    int t = nvt(c);
    a_ldst_q(A, 16, true, t, R_CTX, hi_off(r), 17);
    return t;
}
static int hi_dst(comp *c, int r) { return r < HI_PINNED ? 16 + r : nvt(c); }
static void hi_put(comp *c, int r, int v) {
    if (r >= HI_PINNED) a_ldst_q(A, 16, false, v, R_CTX, hi_off(r), 17);
    else if (v != 16 + r) EM(V_MOV(16 + r, v));
    c->hi_zero &= (uint16_t)~(1u << r);
}
static void zero_hi(comp *c, int r) {
    if (!(c->hi_live >> r & 1) || (c->hi_zero >> r & 1)) return;
    if (r < HI_PINNED) EM(V_ZERO(16 + r));
    else EM(0xA9000000u | (uint32_t)((hi_off(r) >> 3) & 0x7f) << 15 | 31u << 10 | (uint32_t)R_CTX << 5 | 31u); /* stp xzr,xzr */
    c->hi_zero |= (uint16_t)(1u << r);
}
static void vmov(comp *c, int d, int s) { if (d != s) EM(V_MOV(d, s)); }
static void done(comp *c, const x86_insn *in, int r) { if (in->vex) zero_hi(c, r); }

void emit_lit(comp *c, int v, const uint8_t b[16]) {
    if (!comp_grow((void **)&c->lit, &c->litcap, c->nlit + 1, sizeof *c->lit)) { A->full = true; return; }
    c->lit[c->nlit].site = A->p;
    memcpy(c->lit[c->nlit++].b, b, 16);
    EM(0x9C000000u | (uint32_t)v); /* LDR Qv, literal (patched) */
}
static void lit32(comp *c, int v, uint32_t a, uint32_t b, uint32_t d, uint32_t e) { uint32_t w[4] = { a, b, d, e }; emit_lit(c, v, (uint8_t *)w); }

/* vector source operand k: register or 1..16-byte memory (zero-extended) */
static int vs(comp *c, const x86_insn *in, int k) {
    const x86_operand *o = &in->o[k];
    if (o->kind == O_VEC) return o->reg;
    int t = nvt(c);
    load_v(c, in, o->size, t);
    return t;
}
static int dt(comp *c, int d, int a, int b) { return d == a || d == b ? nvt(c) : d; }

/* per-lane op table */
enum { K_NONE, K_3, K_3R, K_2, K_S3, K_FN };
typedef void (*lane_fn)(comp *c, const x86_insn *in, int d, int a, int b);
typedef struct { uint8_t k; uint32_t enc; lane_fn fn; } vrow;

static void fcmp_v(comp *c, int d, int a, int b, int dbl, int p) { /* d may alias */
    uint32_t sz = (uint32_t)dbl << 22, EQ = 0x4E20E400u | sz, GE = 0x6E20E400u | sz, GT = 0x6EA0E400u | sz;
    int inv = 0, t;
    switch (p & 15) {
    case 0: EM(v3(EQ, d, a, b)); break;
    case 1: EM(v3(GT, d, b, a)); break;
    case 2: EM(v3(GE, d, b, a)); break;
    case 4: EM(v3(EQ, d, a, b)); inv = 1; break;
    case 5: EM(v3(GT, d, b, a)); inv = 1; break;
    case 6: EM(v3(GE, d, b, a)); inv = 1; break;
    case 9: EM(v3(GE, d, a, b)); inv = 1; break;
    case 10: EM(v3(GT, d, a, b)); inv = 1; break;
    case 11: EM(V_ZERO(d)); break;
    case 13: EM(v3(GE, d, a, b)); break;
    case 14: EM(v3(GT, d, a, b)); break;
    case 15: EM(V_ZERO(d)); inv = 1; break;
    case 3: case 7: t = nvt(c); EM(v3(EQ, t, a, a)); EM(v3(EQ, d, b, b)); EM(V_AND(d, d, t)); inv = (p & 15) == 3; break;
    case 8: case 12: t = nvt(c); /* eq_uq = !(a<b|a>b); neq_oq = a<b|a>b */
        EM(v3(GT, t, a, b)); EM(v3(GT, d, b, a)); EM(V_ORR(d, d, t)); inv = (p & 15) == 8; break;
    }
    if (inv) EM(V_NOT(d, d));
}
#define LF(n) static void n(comp *c, const x86_insn *in, int d, int a, int b)
#define UNUSED_IN (void)in
LF(l_cmpps) { fcmp_v(c, d, a, b, in->op == X_CMPPD, (int)in->imm); }
LF(l_mulh) {
    bool u = in->op == X_PMULHUW; int t = nvt(c), t2 = nvt(c);
    EM(v3(u ? 0x2E60C000u : 0x0E60C000u, t, a, b)); EM(v3(u ? 0x6E60C000u : 0x4E60C000u, t2, a, b)); EM(v3(0x4E405800u, d, t, t2));
}
LF(l_mulhrs) {
    UNUSED_IN; int t = nvt(c), t2 = nvt(c);
    EM(v3(0x0E60C000u, t, a, b)); EM(v3(0x4E60C000u, t2, a, b));
    EM(v2(0x0F008C00u | 17u << 16, t, t)); EM(v2(0x4F008C00u | 17u << 16, t, t2)); /* RSHRN #15 */
    vmov(c, d, t);
}
LF(l_muludq) { /* 32x32->64 of even elements */
    int t = nvt(c), t2 = nvt(c);
    EM(v2(0x0EA12800u, t, a)); EM(v2(0x0EA12800u, t2, b)); /* XTN .2s */
    EM(v3(in->op == X_PMULUDQ ? 0x2EA0C000u : 0x0EA0C000u, d, t, t2));
}
LF(l_maddwd) { UNUSED_IN; int t = nvt(c), t2 = nvt(c); EM(v3(0x0E60C000u, t, a, b)); EM(v3(0x4E60C000u, t2, a, b)); EM(v3(0x4EA0BC00u, d, t, t2)); }
LF(l_maddubsw) { /* a unsigned, b signed */
    UNUSED_IN; int t = nvt(c), u = nvt(c), w = nvt(c);
    EM(v2(0x2F08A400u, t, a)); EM(v2(0x0F08A400u, u, b)); EM(v3(0x4E609C00u, t, t, u));        /* uxtl, sxtl, mul.8h (low) */
    EM(v2(0x6F08A400u, u, a)); EM(v2(0x4F08A400u, w, b)); EM(v3(0x4E609C00u, u, u, w));        /* high */
    EM(v3(0x4E401800u, w, t, u)); EM(v3(0x4E405800u, t, t, u)); EM(v3(0x4E600C00u, d, w, t)); /* uzp1/uzp2/sqadd */
}
LF(l_sad) { UNUSED_IN; int t = nvt(c); EM(v3(0x6E207400u, t, a, b)); EM(v2(0x6E202800u, t, t)); EM(v2(0x6E602800u, t, t)); EM(v2(0x6EA02800u, d, t)); }
LF(l_sign) {
    uint32_t es = in->op == X_PSIGNB ? 0 : in->op == X_PSIGNW ? 1 : 2, sz = es << 22;
    int t = nvt(c), u = nvt(c), w = nvt(c);
    EM(v2(0x4E20A800u | sz, t, b));      /* cmlt b,#0 */
    EM(v2(0x4E209800u | sz, u, b));      /* cmeq b,#0 */
    EM(v2(0x6E20B800u | sz, w, a));      /* neg a */
    EM(V_BSL(t, w, a)); EM(V_BIC(d, t, u));
}
LF(l_pack) { /* narrow a -> low, b -> high */
    uint32_t sz = in->op == X_PACKSSDW || in->op == X_PACKUSDW ? 1u << 22 : 0;
    uint32_t e = in->op == X_PACKSSWB || in->op == X_PACKSSDW ? 0x0E214800u : 0x2E212800u;
    int t = nvt(c);
    EM(v2(e | sz, t, a)); EM(v2(e | sz | 0x40000000u, t, b)); vmov(c, d, t);
}
LF(l_pshufb) { UNUSED_IN; int t = nvt(c); EM(0x4F04E5E0u | (uint32_t)t); EM(V_AND(t, t, b)); EM(v3(0x4E000000u, d, a, t)); } /* movi t,#0x8f */
LF(l_hsub) {
    int t = nvt(c), u = nvt(c);
    uint32_t es = in->op == X_HSUBPD ? 3 : in->op == X_PHSUBW ? 1 : 2, sub = in->op == X_HSUBPS ? 0x4EA0D400u : in->op == X_HSUBPD ? 0x4EE0D400u : 0x6E208400u | es << 22;
    EM(v3(0x4E001800u | es << 22, t, a, b)); EM(v3(0x4E005800u | es << 22, u, a, b)); EM(v3(sub, d, t, u));
}
LF(l_addsub) {
    int dbl = in->op == X_ADDSUBPD, t = nvt(c), u = nvt(c); uint32_t sz = (uint32_t)dbl << 22;
    EM(v3(0x4EA0D400u | sz, t, a, b)); EM(v3(0x4E20D400u | sz, u, a, b)); /* t=sub (even), u=add (odd) */
    if (dbl) EM(v_ins(3, t, 1, u, 1)); else { EM(v_ins(2, t, 1, u, 1)); EM(v_ins(2, t, 3, u, 3)); }
    vmov(c, d, t);
}
LF(l_dpps) {
    int t = nvt(c), u = nvt(c); unsigned m = (unsigned)in->imm;
    EM(v3(0x6E20DC00u, t, a, b));
    if ((m & 0xF0) != 0xF0) { lit32(c, u, m & 16 ? ~0u : 0, m & 32 ? ~0u : 0, m & 64 ? ~0u : 0, m & 128 ? ~0u : 0); EM(V_AND(t, t, u)); }
    EM(v3(0x6E20D400u, t, t, t)); EM(v3(0x6E20D400u, t, t, t));
    if ((m & 15) != 15) { lit32(c, u, m & 1 ? ~0u : 0, m & 2 ? ~0u : 0, m & 4 ? ~0u : 0, m & 8 ? ~0u : 0); EM(V_AND(t, t, u)); }
    vmov(c, d, t);
}
/* element permutation: out[i] = idx[i]<n ? a[idx] : b[idx-n] for 4x32 / 2x64 */
static void perm4(comp *c, int d, int a, int b, const uint8_t ix[4]) {
    uint8_t k[4]; memcpy(k, ix, 4);
    if (a == b) for (int i = 0; i < 4; i++) k[i] &= 3;
    bool onlya = k[0] < 4 && k[1] < 4 && k[2] < 4 && k[3] < 4, onlyb = k[0] >= 4 && k[1] >= 4 && k[2] >= 4 && k[3] >= 4;
#define IS(p, q, r, s) (k[0] == (p) && k[1] == (q) && k[2] == (r) && k[3] == (s))
    if (IS(0, 1, 2, 3)) { vmov(c, d, a); return; }
    if (IS(4, 5, 6, 7)) { vmov(c, d, b); return; }
    if (onlya || onlyb) {
        int s = onlya ? a : b;
        for (int i = 0; i < 4; i++) k[i] &= 3;
        if (k[0] == k[1] && k[1] == k[2] && k[2] == k[3]) { EM(v_dup(2, d, s, k[0])); return; }
        if (IS(0, 1, 0, 1)) { EM(v_dup(3, d, s, 0)); return; }
        if (IS(2, 3, 2, 3)) { EM(v_dup(3, d, s, 1)); return; }
        if (IS(0, 0, 1, 1)) { EM(v3(0x4E803800u, d, s, s)); return; }
        if (IS(2, 2, 3, 3)) { EM(v3(0x4E807800u, d, s, s)); return; }
        if (IS(0, 2, 0, 2)) { EM(v3(0x4E801800u, d, s, s)); return; }
        if (IS(1, 3, 1, 3)) { EM(v3(0x4E805800u, d, s, s)); return; }
        if (IS(0, 0, 2, 2)) { EM(v3(0x4E802800u, d, s, s)); return; }
        if (IS(1, 1, 3, 3)) { EM(v3(0x4E806800u, d, s, s)); return; }
        if (IS(1, 0, 3, 2)) { EM(v2(0x4EA00800u, d, s)); return; }
        for (int r = 1; r < 4; r++) if (IS(r & 3, (r + 1) & 3, (r + 2) & 3, (r + 3) & 3)) { EM(v_ext(d, s, s, 4 * r)); return; }
        int mism = 0, at = 0;
        for (int i = 0; i < 4; i++) if (k[i] != i) { mism++; at = i; }
        if (mism == 1) { int t = dt(c, d, s, s); vmov(c, t, s); EM(v_ins(2, t, at, s, k[at])); vmov(c, d, t); return; }
        uint8_t m[16];
        for (int i = 0; i < 16; i++) m[i] = (uint8_t)(k[i / 4] * 4 + i % 4);
        int t = nvt(c);
        emit_lit(c, t, m); EM(v3(0x4E000000u, d, s, t));
        return;
    }
    static const struct { uint8_t k[4]; uint32_t e; uint8_t sw; } pt[] = {
        { {0,4,1,5}, 0x4E803800u, 0 }, { {2,6,3,7}, 0x4E807800u, 0 }, { {0,2,4,6}, 0x4E801800u, 0 }, { {1,3,5,7}, 0x4E805800u, 0 },
        { {0,4,2,6}, 0x4E802800u, 0 }, { {1,5,3,7}, 0x4E806800u, 0 }, { {0,1,4,5}, 0x4EC03800u, 0 }, { {2,3,6,7}, 0x4EC07800u, 0 },
        { {4,0,5,1}, 0x4E803800u, 1 }, { {6,2,7,3}, 0x4E807800u, 1 }, { {4,6,0,2}, 0x4E801800u, 1 }, { {5,7,1,3}, 0x4E805800u, 1 },
        { {4,0,6,2}, 0x4E802800u, 1 }, { {5,1,7,3}, 0x4E806800u, 1 }, { {4,5,0,1}, 0x4EC03800u, 1 }, { {6,7,2,3}, 0x4EC07800u, 1 } };
    for (unsigned i = 0; i < sizeof pt / sizeof pt[0]; i++)
        if (!memcmp(k, pt[i].k, 4)) { EM(v3(pt[i].e, d, pt[i].sw ? b : a, pt[i].sw ? a : b)); return; }
    for (int r = 1; r < 4; r++) {
        if (IS(r, r + 1, r + 2, r + 3)) { EM(v_ext(d, a, b, 4 * r)); return; }
        if (IS((r + 4) & 7, (r + 5) & 7, (r + 6) & 7, (r + 7) & 7)) { EM(v_ext(d, b, a, 4 * r)); return; }
    }
    int ma = 0, mb = 0, ms = 0;
    for (int i = 0; i < 4; i++) { ma += k[i] == i; mb += k[i] == i + 4; }
    /* base = a, b, or a dup of element 0's source */
    int base = ma >= mb ? a : b, off = ma >= mb ? 0 : 4;
    ms = ma >= mb ? ma : mb;
    int t = (d != a && d != b) || (d == base && 4 - ms == 1) ? d : nvt(c);
    if (d == base) { /* in-place ins only safe if inserted source is not d's overwritten lanes: single ins */ }
    if (ms >= 1) { if (t != base) EM(V_MOV(t, base)); }
    else { off = 100; EM(v_dup(2, t, k[0] >= 4 ? b : a, k[0] & 3)); }
    for (int i = off == 100 ? 1 : 0; i < 4; i++)
        if (off == 100 || k[i] != i + off) EM(v_ins(2, t, i, k[i] >= 4 ? b : a, k[i] & 3));
    vmov(c, d, t);
#undef IS
}
LF(l_shufps) { unsigned m = (unsigned)in->imm; perm4(c, d, a, b, (uint8_t[4]){ m & 3, (m >> 2) & 3, (uint8_t)(4 + ((m >> 4) & 3)), (uint8_t)(4 + ((m >> 6) & 3)) }); }
LF(l_pshufd) { unsigned m = (unsigned)in->imm; (void)a; perm4(c, d, b, b, (uint8_t[4]){ m & 3, (m >> 2) & 3, (m >> 4) & 3, (m >> 6) & 3 }); }
static void perm2(comp *c, int d, int a, int b, int i0, int i1) { perm4(c, d, a, b, (uint8_t[4]){ (uint8_t)(i0 * 2), (uint8_t)(i0 * 2 + 1), (uint8_t)(i1 * 2), (uint8_t)(i1 * 2 + 1) }); }
LF(l_blendps) { unsigned m = (unsigned)in->imm; perm4(c, d, a, b, (uint8_t[4]){ m & 1 ? 4 : 0, m & 2 ? 5 : 1, m & 4 ? 6 : 2, m & 8 ? 7 : 3 }); }
LF(l_shufbw) { /* PSHUFLW/HW */
    unsigned m = (unsigned)in->imm; bool hi = in->op == X_PSHUFHW; uint8_t t[16]; (void)a;
    for (int i = 0; i < 16; i++) t[i] = (uint8_t)i;
    for (int i = 0; i < 4; i++) { int s = (int)((m >> (2 * i)) & 3) + (hi ? 4 : 0), o = (hi ? 4 : 0) + i; t[2 * o] = (uint8_t)(2 * s); t[2 * o + 1] = (uint8_t)(2 * s + 1); }
    int v = nvt(c); emit_lit(c, v, t); EM(v3(0x4E000000u, d, b, v));
}
LF(l_palignr) {
    int n = (int)in->imm;
    if (n == 0) vmov(c, d, b);
    else if (n < 16) EM(v_ext(d, b, a, n));
    else if (n == 16) vmov(c, d, a);
    else if (n < 32) { int z = nvt(c); EM(V_ZERO(z)); EM(v_ext(d, a, z, n - 16)); }
    else EM(V_ZERO(d));
}
LF(l_pblendw) {
    unsigned imm = (unsigned)in->imm & 0xffu;
    if (imm == 0) { vmov(c, d, a); return; }
    if (imm == 0xffu) { vmov(c, d, b); return; }
    if (((imm ^ (imm >> 1)) & 0x55u) == 0) {
        perm4(c, d, a, b, (uint8_t[4]){
            (imm & 1) ? 4 : 0, (imm & 4) ? 5 : 1, (imm & 16) ? 6 : 2, (imm & 64) ? 7 : 3 });
        return;
    }
    if ((imm & (imm - 1)) == 0) {
        int lane = __builtin_ctz(imm);
        int t = (d != b) ? d : nvt(c);
        vmov(c, t, a); EM(v_ins(1, t, lane, b, lane)); vmov(c, d, t);
        return;
    }
    uint16_t m[8]; for (int i = 0; i < 8; i++) m[i] = imm >> i & 1 ? 0xffff : 0;
    int t = (d != a && d != b) ? d : nvt(c);
    emit_lit(c, t, (uint8_t *)m); EM(V_BSL(t, b, a)); vmov(c, d, t);
}
LF(l_permilpsv) { /* a data, b control */
    UNUSED_IN; int t = nvt(c), u = nvt(c);
    EM(0x4F000460u | (uint32_t)t);                          /* movi t.4s,#3 */
    EM(V_AND(t, t, b));
    lit32(c, u, 0x04040404, 0x04040404, 0x04040404, 0x04040404);
    EM(v3(0x4EA09C00u, t, t, u));                           /* mul.4s : idx*0x04040404 */
    lit32(c, u, 0x03020100, 0x03020100, 0x03020100, 0x03020100);
    EM(v3(0x4EA08400u, t, t, u));
    EM(v3(0x4E000000u, d, a, t));
}
LF(l_permilpdv) { /* bit 1 of each control qword */
    UNUSED_IN; int t = nvt(c), u = nvt(c), w = nvt(c);
    EM(v_shl(3, t, b, 62)); EM(v2(0x4EE0A800u, t, t));      /* all-ones if bit1 */
    EM(v_dup(3, u, a, 0)); EM(v_dup(3, w, a, 1)); EM(V_BSL(t, w, u)); vmov(c, d, t);
}
LF(l_shiftvar) { /* VPSLLV/VPSRLV/VPSRAV */
    bool q = in->op == X_VPSLLVQ || in->op == X_VPSRLVQ, left = in->op == X_VPSLLVD || in->op == X_VPSLLVQ;
    uint32_t sz = (q ? 3u : 2u) << 22; int t = nvt(c), m = nvt(c);
    if (q) { uint64_t w[2] = { 63, 63 }; emit_lit(c, m, (uint8_t *)w); } else EM(0x4F0007E0u | (uint32_t)m); /* movi.4s #31 */
    if (in->op == X_VPSRAVD) { EM(v3(0x6EA06C00u, t, b, m)); EM(v2(0x6EA0B800u, t, t)); EM(v3(0x4EA04400u, d, a, t)); return; } /* umin, neg, sshl */
    EM(v3(0x6E203C00u | sz, m, m, b));                      /* cmhs m, lim, b */
    if (left) EM(v3(0x6E204400u | sz, t, a, b)); else { EM(v2(0x6E20B800u | sz, t, b)); EM(v3(0x6E204400u | sz, t, a, t)); }
    EM(V_AND(d, t, m));
}
#undef LF
static const vrow vt[X_COUNT] = {
#define R3(op, e) [X_##op] = { K_3, e, 0 }
#define R3R(op, e) [X_##op] = { K_3R, e, 0 }
#define R2(op, e) [X_##op] = { K_2, e, 0 }
#define RF(op, f) [X_##op] = { K_FN, 0, f }
#define RS(op, e) [X_##op] = { K_S3, e, 0 }
    R3(ADDPS, 0x4E20D400u), R3(ADDPD, 0x4E60D400u), R3(SUBPS, 0x4EA0D400u), R3(SUBPD, 0x4EE0D400u), R3(MULPS, 0x6E20DC00u), R3(MULPD, 0x6E60DC00u),
    R3(DIVPS, 0x6E20FC00u), R3(DIVPD, 0x6E60FC00u), R3(MINPS, 0x4EA0F400u), R3(MINPD, 0x4EE0F400u), R3(MAXPS, 0x4E20F400u), R3(MAXPD, 0x4E60F400u),
    RS(ADDSS, 0x1E202800u), RS(ADDSD, 0x1E602800u), RS(SUBSS, 0x1E203800u), RS(SUBSD, 0x1E603800u), RS(MULSS, 0x1E200800u), RS(MULSD, 0x1E600800u),
    RS(DIVSS, 0x1E201800u), RS(DIVSD, 0x1E601800u), RS(MAXSS, 0x1E204800u), RS(MAXSD, 0x1E604800u), RS(MINSS, 0x1E205800u), RS(MINSD, 0x1E605800u),
    R2(SQRTPS, 0x6EA1F800u), R2(SQRTPD, 0x6EE1F800u), R2(RCPPS, 0x4EA1D800u), R2(RSQRTPS, 0x6EA1D800u),
    R3(HADDPS, 0x6E20D400u), R3(HADDPD, 0x6E60D400u), RF(HSUBPS, l_hsub), RF(HSUBPD, l_hsub), RF(ADDSUBPS, l_addsub), RF(ADDSUBPD, l_addsub), RF(DPPS, l_dpps),
    R3(ANDPS, 0x4E201C00u), R3(ANDPD, 0x4E201C00u), R3R(ANDNPS, 0x4E601C00u), R3R(ANDNPD, 0x4E601C00u), R3(ORPS, 0x4EA01C00u), R3(ORPD, 0x4EA01C00u),
    R3(XORPS, 0x6E201C00u), R3(XORPD, 0x6E201C00u), R3(PAND, 0x4E201C00u), R3R(PANDN, 0x4E601C00u), R3(POR, 0x4EA01C00u), R3(PXOR, 0x6E201C00u),
    RF(CMPPS, l_cmpps), RF(CMPPD, l_cmpps), RF(SHUFPS, l_shufps), RF(PSHUFD, l_pshufd), RF(VPERMILPS, l_pshufd), RF(BLENDPS, l_blendps), RF(VPBLENDD, l_blendps),
    R3(UNPCKLPS, 0x4E803800u), R3(UNPCKHPS, 0x4E807800u), R3(UNPCKLPD, 0x4EC03800u), R3(UNPCKHPD, 0x4EC07800u),
    R2(CVTDQ2PS, 0x4E21D800u), RF(PALIGNR, l_palignr), RF(PBLENDW, l_pblendw), RF(PSHUFLW, l_shufbw), RF(PSHUFHW, l_shufbw), RF(PSHUFB, l_pshufb),
    RF(VPERMILPSV, l_permilpsv), RF(VPERMILPDV, l_permilpdv),
    R3(PADDB, 0x4E208400u), R3(PADDW, 0x4E608400u), R3(PADDD, 0x4EA08400u), R3(PADDQ, 0x4EE08400u),
    R3(PSUBB, 0x6E208400u), R3(PSUBW, 0x6E608400u), R3(PSUBD, 0x6EA08400u), R3(PSUBQ, 0x6EE08400u),
    R3(PADDSB, 0x4E200C00u), R3(PADDSW, 0x4E600C00u), R3(PADDUSB, 0x6E200C00u), R3(PADDUSW, 0x6E600C00u),
    R3(PSUBSB, 0x4E202C00u), R3(PSUBSW, 0x4E602C00u), R3(PSUBUSB, 0x6E202C00u), R3(PSUBUSW, 0x6E602C00u),
    R3(PCMPEQB, 0x6E208C00u), R3(PCMPEQW, 0x6E608C00u), R3(PCMPEQD, 0x6EA08C00u), R3(PCMPEQQ, 0x6EE08C00u),
    R3(PCMPGTB, 0x4E203400u), R3(PCMPGTW, 0x4E603400u), R3(PCMPGTD, 0x4EA03400u), R3(PCMPGTQ, 0x4EE03400u),
    R3(PMINSB, 0x4E206C00u), R3(PMINSW, 0x4E606C00u), R3(PMINSD, 0x4EA06C00u), R3(PMINUB, 0x6E206C00u), R3(PMINUW, 0x6E606C00u), R3(PMINUD, 0x6EA06C00u),
    R3(PMAXSB, 0x4E206400u), R3(PMAXSW, 0x4E606400u), R3(PMAXSD, 0x4EA06400u), R3(PMAXUB, 0x6E206400u), R3(PMAXUW, 0x6E606400u), R3(PMAXUD, 0x6EA06400u),
    R3(PAVGB, 0x6E201400u), R3(PAVGW, 0x6E601400u),
    R3(PUNPCKLBW, 0x4E003800u), R3(PUNPCKLWD, 0x4E403800u), R3(PUNPCKLDQ, 0x4E803800u), R3(PUNPCKLQDQ, 0x4EC03800u),
    R3(PUNPCKHBW, 0x4E007800u), R3(PUNPCKHWD, 0x4E407800u), R3(PUNPCKHDQ, 0x4E807800u), R3(PUNPCKHQDQ, 0x4EC07800u),
    RF(PACKSSWB, l_pack), RF(PACKSSDW, l_pack), RF(PACKUSWB, l_pack), RF(PACKUSDW, l_pack),
    R3(PMULLW, 0x4E609C00u), R3(PMULLD, 0x4EA09C00u), RF(PMULHW, l_mulh), RF(PMULHUW, l_mulh), RF(PMULHRSW, l_mulhrs), RF(PMULUDQ, l_muludq), RF(PMULDQ, l_muludq),
    RF(PMADDWD, l_maddwd), RF(PMADDUBSW, l_maddubsw), RF(PSADBW, l_sad), RF(PSIGNB, l_sign), RF(PSIGNW, l_sign), RF(PSIGND, l_sign),
    R2(PABSB, 0x4E20B800u), R2(PABSW, 0x4E60B800u), R2(PABSD, 0x4EA0B800u),
    R3(PHADDW, 0x4E60BC00u), R3(PHADDD, 0x4EA0BC00u), RF(PHSUBW, l_hsub), RF(PHSUBD, l_hsub),
    RF(VPSLLVD, l_shiftvar), RF(VPSLLVQ, l_shiftvar), RF(VPSRLVD, l_shiftvar), RF(VPSRLVQ, l_shiftvar), RF(VPSRAVD, l_shiftvar),
};
bool op_is_vec(unsigned op) {
    return (op >= X_MOVAPS && op < X_COUNT) || op == X_VZEROUPPER;
}

static void lane_apply(comp *c, const x86_insn *in, const vrow *r, int d, int a, int b) {
    switch (r->k) {
    case K_3: EM(v3(r->enc, d, a, b)); break;
    case K_3R: EM(v3(r->enc, d, b, a)); break;
    case K_2: EM(v2(r->enc, d, b)); break;
    default: r->fn(c, in, d, a, b); break;
    }
}
/* Scalar FP result in lane 0 of `t`; upper bits from a */
static void merge0(comp *c, int es, int d, int a, int t) {
    if (d == a) { EM(v_ins(es, d, 0, t, 0)); return; }
    if (d == t) { int u = nvt(c); EM(V_MOV(u, a)); EM(v_ins(es, u, 0, t, 0)); EM(V_MOV(d, u)); return; }
    EM(V_MOV(d, a)); EM(v_ins(es, d, 0, t, 0));
}
static bool lower_packed(comp *c, const x86_insn *in, const vrow *r) {
    int last = in->nops - 1;
    if (in->o[last].kind == O_IMM) last--;
    int d = in->o[0].reg, ar = last >= 2 ? in->o[1].reg : in->o[last].reg;
    const x86_operand *bo = &in->o[last];
    bool y = in->o[0].size == 32;
    /* zero idiom */
    if ((in->op == X_XORPS || in->op == X_PXOR || in->op == X_XORPD) && bo->kind == O_VEC && bo->reg == ar) {
        EM(V_ZERO(d));
        if (y) { if (d < HI_PINNED) EM(V_ZERO(16 + d)); else { c->hi_zero &= (uint16_t)~(1u << d); c->hi_live |= (uint16_t)(1u << d); zero_hi(c, d); } c->hi_zero |= (uint16_t)(1u << d); }
        else done(c, in, d);
        return true;
    }
    if (!y) {
        int b = vs(c, in, last);
        lane_apply(c, in, r, d, last >= 2 ? ar : b, b);
        done(c, in, d);
        return true;
    }
    int bl, bh;
    if (bo->kind == O_MEM) { bl = nvt(c); bh = nvt(c); load_v32(c, in, bl, bh); }
    else { bl = bo->reg; bh = -1; }
    int save = c->vt;
    lane_apply(c, in, r, d, last >= 2 ? ar : bl, bl);
    c->vt = save;
    if (bh < 0) bh = hi_src(c, bo->reg);
    int ah = last >= 2 ? (bo->kind == O_VEC && bo->reg == ar ? bh : hi_src(c, ar)) : bh;
    int dh = hi_dst(c, d);
    if (in->op == X_BLENDPS || in->op == X_VPBLENDD) { x86_insn t = *in; t.imm >>= 4; lane_apply(c, &t, r, dh, ah, bh); }
    else lane_apply(c, in, r, dh, ah, bh);
    hi_put(c, d, dh);
    return true;
}
/* FMA3 */
static void fma_lane(comp *c, const x86_insn *in, int d, int s2, int s3) {
    int x, y, z, dbl = in->fma_dbl;
    switch (in->fma_form) { case 0: x = d; y = s3; z = s2; break; case 1: x = s2; y = d; z = s3; break; default: x = s2; y = s3; z = d; break; }
    uint32_t sz = (uint32_t)dbl << 22;
    if (in->fma_scalar) { /* op: 0 +,+ ; 1 fmsub (xy - z); 2 fnmadd (z - xy); 3 fnmsub (-xy - z) */
        static const uint32_t e[4] = { 0x1F000000u, 0x1F208000u, 0x1F008000u, 0x1F200000u };
        uint32_t enc = e[in->fma_op] | sz;
        int t = z == d ? d : nvt(c);
        EM(enc | (uint32_t)(y << 16 | z << 10 | x << 5 | t));
        if (t != d) EM(v_ins(dbl ? 3 : 2, d, 0, t, 0));
        return;
    }
    if (in->fma_op >= 4) { /* fmaddsub / fmsubadd */
        int t = nvt(c), u = nvt(c), es = dbl ? 3 : 2;
        EM(V_MOV(t, z)); EM(v3(0x4E20CC00u | sz, t, x, y));                     /* xy + z */
        EM(V_FNEG(dbl, u, z)); EM(v3(0x4E20CC00u | sz, u, x, y));               /* xy - z */
        int ev = in->fma_op == 4 ? u : t, od = in->fma_op == 4 ? t : u;         /* addsub: even sub, odd add */
        EM(v_ins(es, ev, 1, od, 1)); if (!dbl) EM(v_ins(2, ev, 3, od, 3));
        vmov(c, d, ev);
        return;
    }
    uint32_t enc = (in->fma_op & 2 ? 0x4EA0CC00u : 0x4E20CC00u) | sz;
    bool negz = in->fma_op & 1;
    if (z == d && !negz) { EM(v3(enc, d, x, y)); return; }
    if (z == d && negz && x != d && y != d) { EM(V_FNEG(dbl, d, d)); EM(v3(enc, d, x, y)); return; }
    int t = (z >= VT0 && z != x && z != y) ? z : nvt(c);
    if (negz) EM(V_FNEG(dbl, t, z)); else if (t != z) EM(V_MOV(t, z));
    EM(v3(enc, t, x, y));
    vmov(c, d, t);
}
static void set_flags_zc(comp *c, int z, int cf) { /* z, cf regs hold 0/1; N=V=0, PF=0 */
    if (c->live & (FL_C | FL_Z | FL_S | FL_O)) {
        a_rrr_sh(A, I_ORR, 0, 12, XZR, z, SH_LSL, 2);
        if (cf >= 0) a_rrr_sh(A, I_ORR, 0, 12, 12, cf, SH_LSL, 1);
        a_rmif(A, 12, 0, 15);
        c->fk = FK_ADD;
    }
    if (c->live & FL_P) { a_movi32(A, R_PF, 1); c->pf_bit = true; }
}
static void isnz(comp *c, int d, int v) { /* d = (v == 0) as 0/1 */
    EM(v3(0x6EA0A400u, v, v, v)); EM(v_fmov_xv(d, v)); EM(A_CLZ(1, d, d)); a_lsr_i(A, 1, d, d, 6);
}
static bool lower_ptest(comp *c, const x86_insn *in) {
    int es = in->op == X_PTEST ? 0 : in->op == X_VTESTPS ? 2 : 3;
    bool y = in->o[0].size == 32, cf = c->live & FL_C;
    int a = in->o[0].reg, bl, bh = -1;
    if (in->o[1].kind == O_MEM) { bl = nvt(c); if (y) { bh = nvt(c); load_v32(c, in, bl, bh); } else load_v(c, in, 16, bl); }
    else bl = in->o[1].reg;
    int t = nvt(c), u = nvt(c);
    EM(V_AND(t, a, bl));
    if (cf) EM(V_BIC(u, bl, a));
    if (y) {
        int save = c->vt;
        if (bh < 0) bh = hi_src(c, in->o[1].reg);
        int ah = in->o[1].kind == O_VEC && in->o[1].reg == a ? bh : hi_src(c, a), w;
        if (c->vt + VT0 > 31) w = t; else w = nvt(c);
        if (w == t) { c->bad = true; return false; }
        EM(V_AND(w, ah, bh)); EM(V_ORR(t, t, w));
        if (cf) { EM(V_BIC(w, bh, ah)); EM(V_ORR(u, u, w)); }
        c->vt = save;
    }
    if (es) { EM(v_ushr(es, t, t, (8 << es) - 1)); if (cf) EM(v_ushr(es, u, u, (8 << es) - 1)); }
    isnz(c, 10, t);
    if (cf) isnz(c, 11, u);
    set_flags_zc(c, 10, cf ? 11 : -1);
    return true;
}
/* immediate and xmm-count shifts */
static void shift_imm_lane(comp *c, const x86_insn *in, int d, int s) {
    int n = (int)in->imm, es, kind; /* kind 0 left 1 right logical 2 arithmetic */
    switch (in->op) {
    case X_PSLLW: es = 1; kind = 0; break; case X_PSLLD: es = 2; kind = 0; break; case X_PSLLQ: es = 3; kind = 0; break;
    case X_PSRLW: es = 1; kind = 1; break; case X_PSRLD: es = 2; kind = 1; break; case X_PSRLQ: es = 3; kind = 1; break;
    case X_PSRAW: es = 1; kind = 2; break; case X_PSRAD: es = 2; kind = 2; break;
    case X_PSLLDQ: case X_PSRLDQ: {
        if (n > 15) { EM(V_ZERO(d)); return; }
        if (!n) { vmov(c, d, s); return; }
        int z = nvt(c); EM(V_ZERO(z));
        if (in->op == X_PSLLDQ) EM(v_ext(d, z, s, 16 - n)); else EM(v_ext(d, s, z, n));
        return;
    }
    default: c->bad = true; return;
    }
    int w = 8 << es;
    if (n == 0) { vmov(c, d, s); return; }
    if (n >= w) { if (kind != 2) { EM(V_ZERO(d)); return; } n = w; }
    EM(kind == 0 ? v_shl(es, d, s, n) : kind == 1 ? v_ushr(es, d, s, n) : v_sshr(es, d, s, n));
}
static void shift_count_prep(comp *c, const x86_insn *in, int t, int cnt) {
    int es = in->op == X_PSLLW || in->op == X_PSRLW || in->op == X_PSRAW ? 1 : in->op == X_PSLLQ || in->op == X_PSRLQ ? 3 : 2;
    bool right = !(in->op == X_PSLLW || in->op == X_PSLLD || in->op == X_PSLLQ);
    EM(v2(0x7EA14800u, t, cnt)); EM(v2(0x7E614800u, t, t)); EM(v2(0x7E214800u, t, t)); /* uqxtn s<-d, h<-s, b<-h : saturate to 255 */
    int u = nvt(c);
    EM(0x0F03E7E0u | (uint32_t)u);               /* movi u.8b,#127 */
    EM(v3(0x2E206C00u, t, t, u));                /* umin */
    if (right) EM(v2(0x2E20B800u, t, t));        /* neg.8b */
    EM(v_dup(0, t, t, 0));
    (void)es;
}
static bool lower_shift_v(comp *c, const x86_insn *in) {
    int d = in->o[0].reg, a = in->o[1].reg;
    bool y = in->o[0].size == 32;
    if (in->o[2].kind == O_IMM) {
        shift_imm_lane(c, in, d, a);
        if (!y) { done(c, in, d); return true; }
        c->vt = 0;
        int s = hi_src(c, a), h = hi_dst(c, d);
        shift_imm_lane(c, in, h, s); hi_put(c, d, h);
        return true;
    }
    int cnt = vs(c, in, 2), t = nvt(c);
    shift_count_prep(c, in, t, cnt);
    int es = in->op == X_PSLLW || in->op == X_PSRLW || in->op == X_PSRAW ? 1 : in->op == X_PSLLQ || in->op == X_PSRLQ ? 3 : 2;
    uint32_t enc = (in->op == X_PSRAW || in->op == X_PSRAD ? 0x4E204400u : 0x6E204400u) | (uint32_t)es << 22;
    EM(v3(enc, d, a, t));
    if (!y) { done(c, in, d); return true; }
    int s = hi_src(c, a), h = hi_dst(c, d);
    EM(v3(enc, h, s, t)); hi_put(c, d, h);
    return true;
}
static bool lower_pmov(comp *c, const x86_insn *in) {
    static const uint8_t from[12] = { 0, 0, 0, 1, 1, 2, 0, 0, 0, 1, 1, 2 }, to[12] = { 1, 2, 3, 2, 3, 3, 1, 2, 3, 2, 3, 3 };
    int k = in->op - X_PMOVSXBW, es = from[k], te = to[k];
    uint32_t U = k >= 6 ? 0x20000000u : 0;
    bool y = in->o[0].size == 32;
    int d = in->o[0].reg, s = vs(c, in, 1);
    while (es + 1 < te) { int t = nvt(c); EM(v2(0x0F00A400u | U | (8u << es) << 16, t, s)); s = t; es++; }
    uint32_t e = 0x0F00A400u | U | (8u << es) << 16;
    if (y) { int h = hi_dst(c, d); EM(v2(e | 0x40000000u, h, s)); hi_put(c, d, h); }
    EM(v2(e, d, s));
    if (!y) done(c, in, d);
    return true;
}
static void mov_hi_all(comp *c, int d, int lo) { hi_put(c, d, lo); }

/* convert packed PS/PD <-> DQ */
static bool lower_cvt_v(comp *c, const x86_insn *in) {
    int d = in->o[0].reg; bool y;
    switch (in->op) {
    case X_CVTPS2DQ: case X_CVTTPS2DQ: {
        uint32_t fr = in->op == X_CVTPS2DQ ? 0x6E21E800u : 0x4E21E800u;
        y = in->o[0].size == 32;
        int s, h = -1;
        if (in->o[1].kind == O_MEM && y) { s = nvt(c); h = nvt(c); load_v32(c, in, s, h); } else s = vs(c, in, 1);
        EM(v2(fr, d, s)); EM(v2(0x4EA1B800u, d, d));
        if (!y) { done(c, in, d); return true; }
        if (h < 0) h = hi_src(c, in->o[1].reg);
        int t = hi_dst(c, d); EM(v2(fr, t, h)); EM(v2(0x4EA1B800u, t, t)); hi_put(c, d, t);
        return true;
    }
    case X_CVTPS2PD: case X_CVTDQ2PD: {
        y = in->o[0].size == 32;
        int s = vs(c, in, 1);
        bool ps = in->op == X_CVTPS2PD;
        if (y) { int h = hi_dst(c, d); if (ps) EM(v2(0x4E617800u, h, s)); else { EM(v2(0x4F20A400u, h, s)); EM(v2(0x4E61D800u, h, h)); } hi_put(c, d, h); }
        if (ps) EM(v2(0x0E617800u, d, s)); else { EM(v2(0x0F20A400u, d, s)); EM(v2(0x4E61D800u, d, d)); }
        if (!y) done(c, in, d);
        return true;
    }
    default: { /* PD -> PS / DQ, narrowing; destination xmm */
        y = in->o[1].size == 32;
        int s, h = -1, t = nvt(c);
        if (in->o[1].kind == O_MEM && y) { s = nvt(c); h = nvt(c); load_v32(c, in, s, h); }
        else { s = vs(c, in, 1); if (y) h = hi_src(c, in->o[1].reg); }
        if (in->op == X_CVTPD2PS) { EM(v2(0x0E616800u, t, s)); if (y) EM(v2(0x4E616800u, t, h)); }
        else {
            uint32_t fr = in->op == X_CVTPD2DQ ? 0x6E61E800u : 0x4E61E800u; /* FRINT32X/Z .2d */
            int u = nvt(c);
            EM(v2(fr, u, s)); EM(v2(0x4EE1B800u, u, u)); EM(v2(0x0EA12800u, t, u));
            if (y) { EM(v2(fr, u, h)); EM(v2(0x4EE1B800u, u, u)); EM(v2(0x4EA12800u, t, u)); }
        }
        vmov(c, d, t); done(c, in, d);
        return true;
    }
    }
}
static uint32_t frint_s(unsigned imm) { /* scalar S encodings */
    if (imm & 4) return imm & 8 ? 0x1E27C000u : 0x1E274000u;
    static const uint32_t e[4] = { 0x1E244000u, 0x1E254000u, 0x1E24C000u, 0x1E25C000u };
    return e[imm & 3];
}
static uint32_t frint_v(unsigned imm) {
    if (imm & 4) return imm & 8 ? 0x6EA19800u : 0x6E219800u;
    static const uint32_t e[4] = { 0x4E218800u, 0x4E219800u, 0x4EA18800u, 0x4EA19800u };
    return e[imm & 3];
}
/* one-source scalar op writing lane0 and merging upper from o[1]; enc reads S/D from lane 0 */
static void scalar1(comp *c, const x86_insn *in, uint32_t enc, int es) {
    int d = in->o[0].reg, a = in->vex ? in->o[1].reg : d, b = vs(c, in, 2);
    if (d == a) { EM(v2(enc, d, b)); }           /* NEP: upper bits come from Vd */
    else if (d != b) { EM(V_MOV(d, a)); EM(v2(enc, d, b)); }
    else { int t = nvt(c); EM(V_MOV(t, a)); EM(v2(enc, t, b)); EM(V_MOV(d, t)); }
    (void)es;
    done(c, in, d);
}

bool lower_vec(comp *c, const x86_insn *in) {
    c->vt = 0;
    const vrow *r = &vt[in->op];
    if (r->k == K_S3) {
        int a = in->vex ? in->o[1].reg : in->o[0].reg, d = in->o[0].reg, b = vs(c, in, 2);
        EM(v3(r->enc, d, a, b));
        done(c, in, d);
        return !c->bad;
    }
    if (r->k != K_NONE) return lower_packed(c, in, r) && !c->bad;
    int d = in->o[0].reg, a = in->nops > 1 ? in->o[1].reg : 0, t, u;
    bool y = in->o[0].size == 32;
    switch (in->op) {
    case X_MOVAPS: case X_MOVAPD: case X_MOVDQA: case X_MOVUPS: case X_MOVUPD: case X_MOVDQU: case X_MOVNT: case X_LDDQU:
        if (in->o[0].kind == O_MEM) {
            if (in->o[1].kind == O_GPR) { store_int(c, in, in->o[1].size, H(a)); return !c->bad; } /* MOVNTI */
            if (in->o[1].size == 32) { t = hi_src(c, a); store_v32(c, in, a, t); } else store_v(c, in, 16, a);
            return !c->bad;
        }
        if (in->o[1].kind == O_MEM) {
            if (y) { t = hi_dst(c, d); load_v32(c, in, d, t); hi_put(c, d, t); } else { load_v(c, in, 16, d); done(c, in, d); }
            return !c->bad;
        }
        vmov(c, d, a);
        if (y) { if (d != a) { t = hi_src(c, a); hi_put(c, d, t); } } else done(c, in, d);
        return !c->bad;
    case X_MOVSS: case X_MOVSD: {
        int es = in->op == X_MOVSS ? 2 : 3;
        if (in->o[0].kind == O_MEM) { store_v(c, in, 1 << es, in->o[2].reg); return !c->bad; }
        if (in->o[2].kind == O_MEM) { load_v(c, in, 1 << es, d); done(c, in, d); return !c->bad; }
        merge0(c, es, d, in->vex ? a : d, in->o[2].reg);
        done(c, in, d);
        return !c->bad;
    }
    case X_MOVD:
        if (in->o[0].kind == O_VEC) {
            if (in->o[1].kind == O_MEM) load_v(c, in, in->o[1].size, d);
            else EM(in->o[1].size == 8 ? v_fmov_vx(d, H(a)) : v_fmov_vw(d, H(a)));
            done(c, in, d);
        } else if (in->o[0].kind == O_MEM) store_v(c, in, in->o[0].size, a);
        else EM(in->o[0].size == 8 ? v_fmov_xv(H(d), a) : v_fmov_wv(H(d), a));
        return !c->bad;
    case X_MOVQ:
        if (in->o[0].kind == O_MEM) store_v(c, in, 8, a);
        else {
            if (in->o[1].kind == O_MEM) load_v(c, in, 8, d); else EM(v2(0x1E604000u, d, a)); /* FMOV Dd,Dn zeroes upper */
            done(c, in, d);
        }
        return !c->bad;
    case X_MOVLPS: case X_MOVLPD: case X_MOVHPS: case X_MOVHPD: {
        int lane = in->op == X_MOVHPS || in->op == X_MOVHPD;
        if (in->o[0].kind == O_MEM) {
            if (!lane) store_v(c, in, 8, a);
            else { t = nvt(c); EM(v_dup(3, t, a, 1)); store_v(c, in, 8, t); }
            return !c->bad;
        }
        t = nvt(c);
        load_v(c, in, 8, t);
        if (!in->vex) a = d;
        vmov(c, d, a); EM(v_ins(3, d, lane, t, 0));
        done(c, in, d);
        return !c->bad;
    }
    case X_MOVHLPS: EM(v3(0x4EC07800u, d, in->o[2].reg, in->vex ? a : d)); done(c, in, d); return !c->bad;
    case X_MOVLHPS: EM(v3(0x4EC03800u, d, in->vex ? a : d, in->o[2].reg)); done(c, in, d); return !c->bad;
    case X_MOVSHDUP: case X_MOVSLDUP: case X_MOVDDUP: {
        uint32_t e = in->op == X_MOVSHDUP ? 0x4E806800u : in->op == X_MOVSLDUP ? 0x4E802800u : 0x4EC03800u;
        int s, h = -1;
        if (y && in->o[1].kind == O_MEM) { s = nvt(c); h = nvt(c); load_v32(c, in, s, h); } else s = vs(c, in, 1);
        EM(v3(e, d, s, s));
        if (!y) { done(c, in, d); return !c->bad; }
        if (h < 0) h = hi_src(c, a);
        t = hi_dst(c, d); EM(v3(e, t, h, h)); hi_put(c, d, t);
        return !c->bad;
    }
    case X_PMOVMSKB: {
        int lanes = in->o[1].size == 32 ? 2 : 1;
        uint8_t w[16]; for (int i = 0; i < 16; i++) w[i] = (uint8_t)(1u << (i & 7));
        int l = nvt(c); emit_lit(c, l, w);
        t = nvt(c); u = nvt(c);
        for (int k = 0; k < lanes; k++) {
            int save = c->vt, s = k ? hi_src(c, a) : a;
            EM(v2(0x4E20A800u, t, s)); EM(V_AND(t, t, l)); EM(v_ext(u, t, t, 8)); EM(v3(0x4E003800u, t, t, u)); EM(v2(0x4E71B800u, t, t)); /* cmlt,and,ext,zip1,addv.8h */
            EM(v_fmov_wv(k ? 10 : 11, t));
            c->vt = save;
        }
        if (lanes == 2) a_rrr_sh(A, I_ORR, 0, H(d), 11, 10, SH_LSL, 16); else a_mov(A, 0, H(d), 11);
        return !c->bad;
    }
    case X_MOVMSKPS: case X_MOVMSKPD: {
        int es = in->op == X_MOVMSKPS ? 2 : 3, lanes = in->o[1].size == 32 ? 2 : 1;
        int l = nvt(c); t = nvt(c);
        if (es == 2) lit32(c, l, 0, 1, 2, 3); else { uint64_t w[2] = { 0, 1 }; emit_lit(c, l, (uint8_t *)w); }
        for (int k = 0; k < lanes; k++) {
            int save = c->vt, s = k ? hi_src(c, a) : a;
            EM(v_ushr(es, t, s, (8 << es) - 1)); EM(v3(0x6E204400u | (uint32_t)es << 22, t, t, l));
            if (es == 2) EM(v2(0x4EB1B800u, t, t)); else EM(v2(0x5EF1B800u, t, t)); /* addv.4s / addp d */
            EM(v_fmov_wv(k ? 10 : 11, t));
            c->vt = save;
        }
        if (lanes == 2) a_rrr_sh(A, I_ORR, 0, H(d), 11, 10, SH_LSL, es == 2 ? 4 : 2); else a_mov(A, 0, H(d), 11);
        return !c->bad;
    }
    case X_SQRTSS: scalar1(c, in, 0x1E21C000u, 2); return !c->bad;
    case X_SQRTSD: scalar1(c, in, 0x1E61C000u, 3); return !c->bad;
    case X_RCPSS: scalar1(c, in, 0x5EA1D800u, 2); return !c->bad;
    case X_RSQRTSS: scalar1(c, in, 0x7EA1D800u, 2); return !c->bad;
    case X_CVTSS2SD: scalar1(c, in, 0x1E22C000u, 3); return !c->bad;
    case X_CVTSD2SS: scalar1(c, in, 0x1E624000u, 2); return !c->bad;
    case X_ROUNDSS: scalar1(c, in, frint_s((unsigned)in->imm), 2); return !c->bad;
    case X_ROUNDSD: scalar1(c, in, frint_s((unsigned)in->imm) | 1u << 22, 3); return !c->bad;
    case X_ROUNDPS: case X_ROUNDPD: {
        vrow rr = { K_2, frint_v((unsigned)in->imm) | (in->op == X_ROUNDPD ? 1u << 22 : 0), 0 };
        return lower_packed(c, in, &rr) && !c->bad;
    }
    case X_CVTSI2SS: case X_CVTSI2SD: {
        int s = 10;
        const x86_operand *o = &in->o[2];
        if (o->kind == O_MEM) load_int(c, in, o->size, s); else s = H(o->reg);
        if (in->vex) vmov(c, d, a);
        EM((o->size == 8 ? 0x9E220000u : 0x1E220000u) | (in->op == X_CVTSI2SD ? 1u << 22 : 0) | (uint32_t)(s << 5 | d));
        done(c, in, d);
        return !c->bad;
    }
    case X_CVTTSS2SI: case X_CVTSS2SI: case X_CVTTSD2SI: case X_CVTSD2SI: {
        bool dbl = in->op == X_CVTTSD2SI || in->op == X_CVTSD2SI, z = in->op == X_CVTTSS2SI || in->op == X_CVTTSD2SI, q = in->o[0].size == 8;
        int s = vs(c, in, 1);
        t = nvt(c);
        EM(v2((q ? (z ? 0x1E294000u : 0x1E29C000u) : (z ? 0x1E284000u : 0x1E28C000u)) | (dbl ? 1u << 22 : 0), t, s)); /* FRINT{32,64}{Z,X}: x86 integer-indefinite */
        EM((q ? 0x9E380000u : 0x1E380000u) | (dbl ? 1u << 22 : 0) | (uint32_t)(t << 5 | H(d)));
        return !c->bad;
    }
    case X_CVTPS2DQ: case X_CVTTPS2DQ: case X_CVTPS2PD: case X_CVTDQ2PD: case X_CVTPD2PS: case X_CVTTPD2DQ: case X_CVTPD2DQ:
        return lower_cvt_v(c, in) && !c->bad;
    case X_CVTPH2PS: {
        int s = vs(c, in, 1);
        if (y) { t = hi_dst(c, d); EM(v2(0x4E217800u, t, s)); hi_put(c, d, t); }
        EM(v2(0x0E217800u, d, s));
        if (!y) done(c, in, d);
        return !c->bad;
    }
    case X_CVTPS2PH: {
        bool sw = !(in->imm & 4);
        if (sw) { /* explicit rounding mode */
            static const uint8_t rm[4] = { 0, 2, 1, 3 };
            EM(A_MRS_FPCR(11)); a_mov(A, 1, 12, 11); a_movi32(A, 13, rm[in->imm & 3]); a_bfi(A, 1, 12, 13, 22, 2); EM(A_MSR_FPCR(12));
        }
        t = nvt(c);
        EM(v2(0x0E216800u, t, a));
        if (in->o[1].size == 32) { u = hi_src(c, a); EM(v2(0x4E216800u, t, u)); }
        if (sw) EM(A_MSR_FPCR(11));
        if (in->o[0].kind == O_MEM) store_v(c, in, in->o[0].size, t);
        else { vmov(c, d, t); done(c, in, d); }
        return !c->bad;
    }
    case X_CMPSS: case X_CMPSD: {
        int es = in->op == X_CMPSS ? 2 : 3, aa = in->vex ? a : d, b = vs(c, in, 2);
        t = nvt(c);
        fcmp_v(c, t, aa, b, es == 3, (int)in->imm);
        merge0(c, es, d, aa, t);
        done(c, in, d);
        return !c->bad;
    }
    case X_UCOMISS: case X_UCOMISD: case X_COMISS: case X_COMISD: {
        bool dbl = in->op == X_UCOMISD || in->op == X_COMISD;
        int b = vs(c, in, 1);
        if (!(c->live & FL_ALL)) return !c->bad;
        EM(0x1E202000u | (dbl ? 1u << 22 : 0) | (uint32_t)(b << 16 | d << 5));
        if (c->live & FL_P) { a_cset(A, R_PF, A_VC); c->pf_bit = true; } /* 1 = ordered = odd parity = PF 0 */
        EM(A_AXFLAG);
        c->fk = FK_SUB;
        return !c->bad;
    }
    case X_SHUFPD: {
        unsigned m = (unsigned)in->imm; int bl, bh = -1;
        int aa = in->vex ? a : d;
        if (y && in->o[2].kind == O_MEM) { bl = nvt(c); bh = nvt(c); load_v32(c, in, bl, bh); } else bl = vs(c, in, 2);
        int save = c->vt;
        perm2(c, d, aa, bl, m & 1, 2 + ((m >> 1) & 1));
        if (!y) { done(c, in, d); return !c->bad; }
        c->vt = save;
        if (bh < 0) bh = hi_src(c, in->o[2].reg);
        t = in->o[2].kind == O_VEC && in->o[2].reg == aa ? bh : hi_src(c, aa); u = hi_dst(c, d);
        perm2(c, u, t, bh, (m >> 2) & 1, 2 + ((m >> 3) & 1)); hi_put(c, d, u);
        return !c->bad;
    }
    case X_BLENDPD: {
        unsigned m = (unsigned)in->imm; x86_insn n = *in;
        n.op = X_BLENDPS; n.imm = (m & 1 ? 3 : 0) | (m & 2 ? 12 : 0) | (m & 4 ? 0x30 : 0) | (m & 8 ? 0xC0 : 0);
        return lower_packed(c, &n, &vt[X_BLENDPS]) && !c->bad;
    }
    case X_VPERMILPD: {
        unsigned m = (unsigned)in->imm; int s, h = -1;
        if (y && in->o[1].kind == O_MEM) { s = nvt(c); h = nvt(c); load_v32(c, in, s, h); } else s = vs(c, in, 1);
        int save = c->vt;
        perm2(c, d, s, s, m & 1, (m >> 1) & 1);
        if (!y) { done(c, in, d); return !c->bad; }
        c->vt = save;
        if (h < 0) h = hi_src(c, a);
        u = hi_dst(c, d); perm2(c, u, h, h, (m >> 2) & 1, (m >> 3) & 1); hi_put(c, d, u);
        return !c->bad;
    }
    case X_BLENDVPS: case X_BLENDVPD: case X_PBLENDVB: {
        uint32_t e = in->op == X_BLENDVPS ? 0x4EA0A800u : in->op == X_BLENDVPD ? 0x4EE0A800u : 0x4E20A800u;
        int aa = in->vex ? a : d, m = in->o[3].reg, bl, bh = -1;
        if (y && in->o[2].kind == O_MEM) { bl = nvt(c); bh = nvt(c); load_v32(c, in, bl, bh); } else bl = vs(c, in, 2);
        int save = c->vt;
        t = (d != bl && d != aa) ? d : nvt(c);
        EM(v2(e, t, m)); EM(V_BSL(t, bl, aa)); vmov(c, d, t);
        if (!y) { done(c, in, d); return !c->bad; }
        c->vt = save;
        if (bh < 0) bh = hi_src(c, in->o[2].reg);
        int ah = hi_src(c, aa), mh = hi_src(c, m);
        int dh = hi_dst(c, d);
        t = (dh != bh && dh != ah) ? dh : nvt(c);
        EM(v2(e, t, mh)); EM(V_BSL(t, bh, ah)); hi_put(c, d, t);
        return !c->bad;
    }
    case X_INSERTPS: {
        unsigned m = (unsigned)in->imm; int aa = in->vex ? a : d, b = vs(c, in, 2), si = in->o[2].kind == O_MEM ? 0 : (int)(m >> 6) & 3;
        t = d == b || d != aa ? nvt(c) : d;
        vmov(c, t, aa);
        EM(v_ins(2, t, (m >> 4) & 3, b, si));
        for (int i = 0; i < 4; i++) if (m >> i & 1) EM(v_ins_g(2, t, i, XZR));
        vmov(c, d, t); done(c, in, d);
        return !c->bad;
    }
    case X_EXTRACTPS: case X_PEXTRD: case X_PEXTRB: case X_PEXTRW: {
        int es = in->op == X_PEXTRB ? 0 : in->op == X_PEXTRW ? 1 : in->op == X_PEXTRD && in->o[0].size == 8 ? 3 : 2;
        int i = (int)in->imm & ((16 >> es) - 1);
        if (in->o[0].kind == O_MEM) {
            if (es >= 2 || mem_ordered(c)) { EM(v_umov(es, 10, a, i)); store_int(c, in, 1 << es, 10); }
            else { t = nvt(c); EM(v_dup(es, t, a, i)); store_v(c, in, 1 << es, t); }
        } else EM(v_umov(es, H(in->o[0].high8 ? d + 4u : (unsigned)d), a, i));
        return !c->bad;
    }
    case X_PINSRB: case X_PINSRW: case X_PINSRD: {
        const x86_operand *o = &in->o[2];
        int es = in->op == X_PINSRB ? 0 : in->op == X_PINSRW ? 1 : o->size == 8 ? 3 : 2, i = (int)in->imm & ((16 >> es) - 1), g = 10;
        if (o->kind == O_MEM) load_int(c, in, 1 << es, 10); else g = H(o->high8 ? o->reg + 4u : o->reg);
        vmov(c, d, in->vex ? a : d); EM(v_ins_g(es, d, i, g)); done(c, in, d);
        return !c->bad;
    }
    case X_VBROADCASTSS: case X_VBROADCASTSD: case X_VPBROADCASTB: case X_VPBROADCASTW: case X_VPBROADCASTD: case X_VPBROADCASTQ: {
        int es = in->op == X_VPBROADCASTB ? 0 : in->op == X_VPBROADCASTW ? 1 : in->op == X_VBROADCASTSS || in->op == X_VPBROADCASTD ? 2 : 3;
        if (in->o[1].kind == O_MEM) {
            if (mem_ordered(c)) { load_int(c, in, 1 << es, 10); EM(v_dup_g(es, d, 10)); }
            else { int e = addr_ea(c, in); EM(0x4D40C000u | (uint32_t)es << 10 | (uint32_t)(e << 5 | d)); } /* LD1R */
        } else EM(v_dup(es, d, a, 0));
        if (y) mov_hi_all(c, d, d); else done(c, in, d);
        return !c->bad;
    }
    case X_VBROADCASTF128: case X_VBROADCASTI128: load_v(c, in, 16, d); mov_hi_all(c, d, d); return !c->bad;
    case X_VINSERTF128: case X_VINSERTI128: {
        int b;
        if (in->o[2].kind == O_MEM) { b = nvt(c); load_v(c, in, 16, b); } else b = in->o[2].reg;
        if (in->imm & 1) { hi_put(c, d, b); vmov(c, d, a); }
        else { if (d != a) { t = hi_src(c, a); hi_put(c, d, t); } vmov(c, d, b); }
        return !c->bad;
    }
    case X_VEXTRACTF128: case X_VEXTRACTI128:
        t = in->imm & 1 ? hi_src(c, a) : a;
        if (in->o[0].kind == O_MEM) store_v(c, in, 16, t);
        else { vmov(c, d, t); done(c, in, d); }
        return !c->bad;
    case X_VPERM2F128: case X_VPERM2I128: {
        unsigned m = (unsigned)in->imm; int src[4], pick[2];
        src[0] = a;
        if (in->o[2].kind == O_MEM) { src[2] = nvt(c); src[3] = nvt(c); load_v32(c, in, src[2], src[3]); }
        else { src[2] = in->o[2].reg; src[3] = -1; }
        src[1] = -1;
        for (int k = 0; k < 2; k++) {
            unsigned s = (m >> (4 * k)) & 3;
            if (m >> (4 * k) & 8) pick[k] = -1;
            else { if (src[s] < 0) src[s] = hi_src(c, s == 1 ? a : in->o[2].reg); pick[k] = src[s]; }
        }
        t = nvt(c);
        if (pick[0] < 0) EM(V_ZERO(t)); else EM(V_MOV(t, pick[0]));
        if (pick[1] < 0) { u = nvt(c); EM(V_ZERO(u)); hi_put(c, d, u); } else hi_put(c, d, pick[1]);
        EM(V_MOV(d, t));
        return !c->bad;
    }
    case X_VPERMQ: case X_VPERMPD: {
        unsigned m = (unsigned)in->imm; int s[2];
        if (in->o[1].kind == O_MEM) { s[0] = nvt(c); s[1] = nvt(c); load_v32(c, in, s[0], s[1]); }
        else { s[0] = a; s[1] = hi_src(c, a); }
        t = nvt(c); u = nvt(c);
        for (int k = 0; k < 2; k++) {
            int i0 = (m >> (4 * k)) & 3, i1 = (m >> (4 * k + 2)) & 3, o = k ? u : t;
            if (i0 >> 1 == i1 >> 1) perm2(c, o, s[i0 >> 1], s[i0 >> 1], i0 & 1, i1 & 1);
            else perm2(c, o, s[i0 >> 1], s[i1 >> 1], i0 & 1, 2 + (i1 & 1));
        }
        EM(V_MOV(d, t)); hi_put(c, d, u);
        return !c->bad;
    }
    case X_VPERMD: case X_VPERMPS: { /* o[1] indices, o[2] data */
        int p = nvt(c), q = nvt(c), k = nvt(c), w = nvt(c), ih;
        if (in->o[2].kind == O_MEM) load_v32(c, in, p, q);
        else {
            EM(V_MOV(p, in->o[2].reg));
            if (in->o[2].reg < HI_PINNED) EM(V_MOV(q, 16 + in->o[2].reg)); else a_ldst_q(A, 16, true, q, R_CTX, hi_off(in->o[2].reg), 17);
        }
        ih = a < HI_PINNED ? 16 + a : nvt(c);
        if (a >= HI_PINNED) a_ldst_q(A, 16, true, ih, R_CTX, hi_off(a), 17);
        for (int lane = 0; lane < 2; lane++) {
            int ix = lane ? ih : a, o = lane && d >= HI_PINNED ? w : lane ? 16 + d : d;
            if (!lane && d == ih) return false;
            EM(0x4F0004E0u | (uint32_t)k);                 /* movi k.4s,#7 */
            EM(V_AND(k, k, ix));
            EM(v_shl(2, k, k, 2));                         /* byte offset */
            EM(v3(0x4E002800u, k, k, k)); EM(v3(0x4E402800u, k, k, k)); /* trn1.16b, trn1.8h: replicate byte 0 */
            lit32(c, w, 0x03020100, 0x03020100, 0x03020100, 0x03020100);
            EM(v3(0x4E208400u, k, k, w));
            EM(0x4E002000u | (uint32_t)(k << 16 | p << 5 | o));
            if (lane && o == w) hi_put(c, d, w); else if (lane) c->hi_zero &= (uint16_t)~(1u << d);
        }
        return !c->bad;
    }
    case X_VMASKMOVPS: case X_VMASKMOVPD: case X_VPMASKMOVD: case X_VPMASKMOVQ: {
        int es = in->op == X_VMASKMOVPS || in->op == X_VPMASKMOVD ? 4 : 8;
        bool st = in->o[0].kind == O_MEM;
        int e = addr_ea(c, in);
        a_ldst(A, 8, false, e, R_CTX, CTX(ea), 17);
        uint64_t arg = (uint64_t)es | (st ? 0x100 : 0) | (in->L ? 0x200 : 0) | (uint64_t)(st ? in->o[2].reg : d) << 16 | (uint64_t)a << 24;
        if (c->a->cfg.tso != CPU_TSO_NONE) EM(A_DMB_ISH);
        call_spill(c, h_maskmov, arg);
        if (c->a->cfg.tso != CPU_TSO_NONE) EM(A_DMB_ISH);
        if (!st) c->hi_zero &= (uint16_t)~(1u << d);
        return !c->bad;
    }
    case X_PCMPESTRI: case X_PCMPESTRM: case X_PCMPISTRI: case X_PCMPISTRM: {
        uint64_t arg = (uint64_t)(in->op - X_PCMPESTRI) | (uint64_t)(uint8_t)in->imm << 8 | (uint64_t)d << 16 | (uint64_t)a << 24 | (uint64_t)in->vex << 33 | (uint64_t)in->W << 34;
        if (in->o[1].kind == O_MEM) {
            t = nvt(c); load_v(c, in, 16, t);
            a_ldst_q(A, 16, false, t, R_CTX, CTX(xscr), 17); arg |= 1ull << 32;
        }
        call_spill(c, h_pcmpstr, arg);
        c->fk = FK_SUB; c->pf_bit = false;
        if (in->op == X_PCMPESTRM || in->op == X_PCMPISTRM) c->hi_zero &= (uint16_t)~1u;
        return !c->bad;
    }
    case X_INSERTQ: {
        int len = (int)in->imm & 63, idx = (int)(in->imm >> 8) & 63;
        if (!len) len = 64;
        if (len + idx > 64) len = 64 - idx; /* architecturally undefined */
        EM(v_fmov_xv(10, d)); EM(v_fmov_xv(11, a)); a_bfi(A, 1, 10, 11, idx, len); EM(v_fmov_vx(d, 10));
        return !c->bad;
    }
    case X_EXTRQ: {
        int len = (int)in->imm & 63, idx = (int)(in->imm >> 8) & 63;
        if (!len) len = 64;
        if (len + idx > 64) len = 64 - idx;
        EM(v_fmov_xv(10, d)); a_ubfx(A, 1, 10, 10, idx, len); EM(v_fmov_vx(d, 10));
        return !c->bad;
    }
    case X_AESIMC: { int s = vs(c, in, 1); EM(v2(0x4E287800u, d, s)); done(c, in, d); return !c->bad; }
    case X_AESENC: case X_AESENCLAST: case X_AESDEC: case X_AESDECLAST: {
        int s = vs(c, in, 2), z = nvt(c); t = nvt(c);
        bool enc = in->op == X_AESENC || in->op == X_AESENCLAST;
        EM(V_MOV(t, in->vex ? a : d)); EM(V_ZERO(z));
        EM(v2(enc ? 0x4E284800u : 0x4E285800u, t, z));
        if (in->op == X_AESENC || in->op == X_AESDEC) EM(v2(enc ? 0x4E286800u : 0x4E287800u, t, t));
        EM(V_EOR(d, t, s)); done(c, in, d);
        return !c->bad;
    }
    case X_PHMINPOSUW: {
        int s = vs(c, in, 1), m, ix; uint16_t w[8] = { 0, 1, 2, 3, 4, 5, 6, 7 };
        t = nvt(c); m = nvt(c); ix = nvt(c);
        EM(v2(0x6E71A800u, t, s));                                   /* uminv.8h */
        EM(v_dup(1, m, t, 0)); EM(v3(0x6E608C00u, m, m, s)); EM(V_NOT(m, m)); /* ~(s == min) */
        emit_lit(c, ix, (uint8_t *)w); EM(V_ORR(m, m, ix)); EM(v2(0x6E71A800u, m, m)); /* first index */
        EM(v_ins(1, t, 1, m, 0)); EM(v2(0x1E604000u, d, t));         /* fmov d: upper zero */
        done(c, in, d);
        return !c->bad;
    }
    case X_VTESTPS: case X_VTESTPD: case X_PTEST: return lower_ptest(c, in) && !c->bad;
    case X_VZEROUPPER:
        for (int i = 0; i < 16; i++) zero_hi(c, i);
        return true;
    case X_VZEROALL:
        for (int i = 0; i < 16; i++) { EM(V_ZERO(i)); zero_hi(c, i); }
        return true;
    case X_FMA: {
        int s2 = in->o[1].reg, s3, h3 = -1;
        if (in->o[2].kind == O_MEM && y) { s3 = nvt(c); h3 = nvt(c); load_v32(c, in, s3, h3); } else s3 = vs(c, in, 2);
        int save = c->vt;
        fma_lane(c, in, d, s2, s3);
        if (!y) { done(c, in, d); return !c->bad; }
        c->vt = save;
        if (h3 < 0) h3 = hi_src(c, in->o[2].reg);
        int h2 = s2 == in->o[2].reg && in->o[2].kind == O_VEC ? h3 : hi_src(c, s2);
        int dh = d < HI_PINNED ? 16 + d : nvt(c);
        if (d >= HI_PINNED) a_ldst_q(A, 16, true, dh, R_CTX, hi_off(d), 17);
        fma_lane(c, in, dh, h2, h3);
        hi_put(c, d, dh);
        return !c->bad;
    }
    case X_PSLLW: case X_PSLLD: case X_PSLLQ: case X_PSRLW: case X_PSRLD: case X_PSRLQ: case X_PSRAW: case X_PSRAD: case X_PSLLDQ: case X_PSRLDQ:
        return lower_shift_v(c, in) && !c->bad;
    case X_PMOVSXBW: case X_PMOVSXBD: case X_PMOVSXBQ: case X_PMOVSXWD: case X_PMOVSXWQ: case X_PMOVSXDQ:
    case X_PMOVZXBW: case X_PMOVZXBD: case X_PMOVZXBQ: case X_PMOVZXWD: case X_PMOVZXWQ: case X_PMOVZXDQ: return lower_pmov(c, in) && !c->bad;
    default: return false;
    }
}
