/* Integer, flag, control-flow and memory lowering. */
#include "aot_int.h"
#include <string.h>

const uint8_t G2H[16] = { 4, 0, 1, 19, 27, 20, 21, 22, 2, 3, 5, 6, 23, 24, 25, 26 };
enum { T_EA = 16, T_EA2 = 17, T_S = 10, T_D = 11, T2 = 12, T3 = 13, T4 = 14, T5 = 15, T6 = 9, T7 = 8 };
#define A (&c->as)

/* memory */
typedef struct { int base; int64_t off; int idx, sh; } amode;

static amode addr(comp *c, const x86_insn *in, int size) {
    amode m = { -1, 0, -1, 0 };
    if (in->riprel) {
        if (in->addr32) c->bad = true;
        uint64_t target = (uint64_t)in->disp;
        if (!in->seg) {
            if (c->rip_base_ok) {
                int64_t d = (int64_t)(target - c->rip_base);
                if (d > -(1ll << 24) && d < (1ll << 24)) {
                    m.base = T7; m.off = d;
                    return m;
                }
            }
            a_movi(A, T7, target);
            c->rip_base = target; c->rip_base_ok = true;
            m.base = T7;
            return m;
        }
        a_movi(A, T_EA, target); m.base = T_EA; goto seg;
    }
    if (in->addr32) { /* 32-bit effective address */
        a_movi32(A, T_EA, (uint32_t)in->disp);
        if (in->base != X86_NOREG) a_rrr(A, I_ADD, 0, T_EA, T_EA, H(in->base));
        if (in->index != X86_NOREG) a_rrr_sh(A, I_ADD, 0, T_EA, T_EA, H(in->index), SH_LSL, in->scale);
        m.base = T_EA;
        goto seg;
    }
    if (in->base == X86_NOREG) {
        if (in->index == X86_NOREG) {
            if (in->seg == 5 && in->disp >= 0 && in->disp < 4096) { /* gs:[const] */
                a_ldst(A, 8, true, T_EA, R_CTX, CTX(gs_base), T_EA2);
                m.base = T_EA; m.off = in->disp;
                return m;
            }
            a_movi(A, T_EA, (uint64_t)in->disp); m.base = T_EA; goto seg;
        }
        a_lsl_i(A, 1, T_EA, H(in->index), in->scale);
        m.base = T_EA; m.off = in->disp;
        goto seg;
    }
    if (in->index == X86_NOREG) { m.base = H(in->base); m.off = in->disp; goto seg; }
    if (in->disp == 0 && !in->seg && size > 0 && size <= 16 && (in->scale == 0 || (1 << in->scale) == size)) {
        m.base = H(in->base); m.idx = H(in->index); m.sh = in->scale ? 1 : 0;
        return m;
    }
    a_rrr_sh(A, I_ADD, 1, T_EA, H(in->base), H(in->index), SH_LSL, in->scale);
    m.base = T_EA; m.off = in->disp;
seg:
    if (in->seg == 5) {
        a_ldst(A, 8, true, T_EA2, R_CTX, CTX(gs_base), T_EA2);
        a_rrr(A, I_ADD, 1, T_EA, m.base, T_EA2);
        m.base = T_EA;
    } else if (in->seg == 4) c->bad = true;
    return m;
}
static int amode_reg(comp *c, amode m, int lo, int hi, int64_t *rem) { /* fold offset unless lo<=off<hi */
    *rem = 0;
    if (m.idx >= 0) { a_rrr_sh(A, I_ADD, 1, T_EA, m.base, m.idx, SH_LSL, m.sh ? c->cur->scale : 0); return T_EA; }
    if (m.off >= lo && m.off < hi) { *rem = m.off; return m.base; }
    if (m.off == 0) return m.base;
    if (lo < hi) {
        int64_t base_hi = (m.off - lo) & ~4095ll;
        int64_t tail = m.off - base_hi;
        if (tail >= lo && tail < hi && base_hi != 0) {
            uint64_t uh = base_hi < 0 ? (uint64_t)-base_hi : (uint64_t)base_hi;
            if (a_addsub_imm_ok(uh)) {
                a_addsub_imm(A, 1, base_hi < 0, false, T_EA, m.base, (uint32_t)uh);
                *rem = tail;
                return T_EA;
            }
        }
    }
    uint64_t u = m.off < 0 ? (uint64_t)-m.off : (uint64_t)m.off;
    if (a_addsub_imm_ok(u)) a_addsub_imm(A, 1, m.off < 0, false, T_EA, m.base, (uint32_t)u);
    else if (u < (1u << 24)) {
        a_addsub_imm(A, 1, m.off < 0, false, T_EA, m.base, (uint32_t)(u & 0xfff000));
        a_addsub_imm(A, 1, m.off < 0, false, T_EA, T_EA, (uint32_t)(u & 0xfff));
    } else { a_movi(A, T_EA2, (uint64_t)m.off); a_rrr(A, I_ADD, 1, T_EA, m.base, T_EA2); }
    return T_EA;
}
int addr_ea(comp *c, const x86_insn *in) { int64_t r; return amode_reg(c, addr(c, in, 0), 0, 0, &r); }

bool mem_ordered(comp *c) { return soft_order(c->a) && !c->cur_elide; }
static int lg(int size) { return size == 16 ? 4 : size == 8 ? 3 : size == 4 ? 2 : size == 2 ? 1 : 0; }

static void ldst_mode(comp *c, amode m, int size, bool load, int t) {
    if (m.idx >= 0) {
        EM(0x38206800u | (uint32_t)lg(size) << 30 | (load ? 1u << 22 : 0) | (uint32_t)m.sh << 12 | (uint32_t)(m.idx << 16 | m.base << 5 | t));
        return;
    }
    if (m.off >= 4096 * size || m.off < -256 || ((m.off & (size - 1)) && m.off >= 256)) {
        int64_t r;
        if ((m.off & (size - 1)) == 0) m.base = amode_reg(c, m, 0, 4096 * size, &r);
        else m.base = amode_reg(c, m, -256, 256, &r);
        m.off = r;
    }
    a_ldst(A, size, load, t, m.base, m.off, T_EA2);
}
static void ldst_mode_v(comp *c, amode m, int size, bool load, int v) {
    if (m.idx >= 0) {
        int l = lg(size);
        EM(0x3C206800u | (uint32_t)(l & 3) << 30 | (l == 4 ? 1u << 23 : 0) | (load ? 1u << 22 : 0) | (uint32_t)m.sh << 12 | (uint32_t)(m.idx << 16 | m.base << 5 | v));
        return;
    }
    if (m.off >= 4096 * size || m.off < -256 || ((m.off & (size - 1)) && m.off >= 256)) {
        int64_t r;
        if ((m.off & (size - 1)) == 0) m.base = amode_reg(c, m, 0, 4096 * size, &r);
        else m.base = amode_reg(c, m, -256, 256, &r);
        m.off = r;
    }
    a_ldst_q(A, size, load, v, m.base, m.off, T_EA2);
}
static void ordered_ldst(comp *c, amode m, int size, bool load, int t) {
    int64_t r;
    uint32_t sz = (uint32_t)lg(size) << 30;
    if (load && !c->a->cfg.tso_rcpc) { int b = amode_reg(c, m, 0, 0, &r); EM(0x08DFFC00u | sz | (uint32_t)(b << 5 | t)); return; }
    int b = amode_reg(c, m, -256, 256, &r);
    EM((load ? 0x19400000u : 0x19000000u) | sz | ((uint32_t)r & 0x1ff) << 12 | (uint32_t)(b << 5 | t));
}
void load_int(comp *c, const x86_insn *in, int size, int dst) {
    amode m = addr(c, in, size);
    if (mem_ordered(c)) ordered_ldst(c, m, size, true, dst); else ldst_mode(c, m, size, true, dst);
}
void store_int(comp *c, const x86_insn *in, int size, int src) {
    amode m = addr(c, in, size);
    if (mem_ordered(c)) ordered_ldst(c, m, size, false, src); else ldst_mode(c, m, size, false, src);
}
/* access through an already materialised EA register */
static void ldst_at(comp *c, int ea, int size, bool load, int t) {
    uint32_t sz = (uint32_t)lg(size) << 30;
    if (mem_ordered(c)) EM((load ? 0x08DFFC00u : 0x089FFC00u) | sz | (uint32_t)(ea << 5 | t));
    else a_ldst(A, size, load, t, ea, 0, T_EA2);
}
/* 8-byte ordered pieces of a 16/32-byte vector access (T_S/T_D carry data pairs, T_EA2 the address when no offset form exists) */
static bool split_v(comp *c, const x86_insn *in, bool load, int lo, int hi) {
    if (!c->a->cfg.tso_split_vec || !mem_ordered(c)) return false;
    int64_t r;
    int n = hi >= 0 ? 4 : 2;
    bool off = !load || c->a->cfg.tso_rcpc; /* STLUR / LDAPUR take simm9, LDAR does not */
    amode m = addr(c, in, 32);
    int b = off ? amode_reg(c, m, -256, 256 - 8 * n + 1, &r) : amode_reg(c, m, 0, 0, &r);
    for (int lane = 0; lane < n; lane += 2) {
        int v = lane == 0 ? lo : hi;
        int64_t o0 = r + 8 * lane, o1 = o0 + 8;
        if (!load) {
            EM(v_fmov_xv(T_S, v));
            EM(v_umov(3, T_D, v, 1));
            EM(0xD9000000u | ((uint32_t)o0 & 0x1ff) << 12 | (uint32_t)(b << 5 | T_S));
            EM(0xD9000000u | ((uint32_t)o1 & 0x1ff) << 12 | (uint32_t)(b << 5 | T_D));
            continue;
        }
        if (off) {
            EM(0xD9400000u | ((uint32_t)o0 & 0x1ff) << 12 | (uint32_t)(b << 5 | T_S));
            EM(0xD9400000u | ((uint32_t)o1 & 0x1ff) << 12 | (uint32_t)(b << 5 | T_D));
        } else {
            int e0 = b;
            if (lane) { a_addsub_imm(A, 1, false, false, T_EA2, b, (uint32_t)(8 * lane)); e0 = T_EA2; }
            EM(0xC8DFFC00u | (uint32_t)(e0 << 5 | T_S));
            a_addsub_imm(A, 1, false, false, T_EA2, b, (uint32_t)(8 * (lane + 1)));
            EM(0xC8DFFC00u | (uint32_t)(T_EA2 << 5 | T_D));
        }
        EM(v_fmov_vx(v, T_S));
        EM(v_ins_g(3, v, 1, T_D));
    }
    return true;
}
void load_v(comp *c, const x86_insn *in, int size, int v) {
    if (size < 16 && mem_ordered(c)) {
        load_int(c, in, size, T_S);
        if (size == 8) EM(v_fmov_vx(v, T_S)); else EM(v_fmov_vw(v, T_S));
        return;
    }
    if (size == 16 && split_v(c, in, true, v, -1)) return;
    ldst_mode_v(c, addr(c, in, size), size, true, v);
    if (size == 16 && mem_ordered(c)) EM(A_DMB_ISHLD);
}
void store_v(comp *c, const x86_insn *in, int size, int v) {
    if (size < 16 && mem_ordered(c)) {
        if (size == 8) EM(v_fmov_xv(T_S, v)); else EM(v_fmov_wv(T_S, v));
        store_int(c, in, size, T_S);
        return;
    }
    if (size == 16 && split_v(c, in, false, v, -1)) return;
    if (size == 16 && mem_ordered(c)) EM(A_DMB_ISHST);
    ldst_mode_v(c, addr(c, in, size), size, false, v);
}
static void pair_q(comp *c, const x86_insn *in, bool load, int lo, int hi) {
    amode m = addr(c, in, 32);
    int64_t r;
    int b = amode_reg(c, m, -1024, 1009, &r);
    if (r & 15) { m.base = b; m.off = r; b = amode_reg(c, m, 0, 0, &r); }
    EM((load ? 0xAD400000u : 0xAD000000u) | ((uint32_t)(r >> 4) & 0x7f) << 15 | (uint32_t)(hi << 10 | b << 5 | lo));
}
void load_v32(comp *c, const x86_insn *in, int lo, int hi) { if (split_v(c, in, true, lo, hi)) return; pair_q(c, in, true, lo, hi); if (mem_ordered(c)) EM(A_DMB_ISHLD); }
void store_v32(comp *c, const x86_insn *in, int lo, int hi) { if (split_v(c, in, false, lo, hi)) return; if (mem_ordered(c)) EM(A_DMB_ISHST); pair_q(c, in, false, lo, hi); }

/* cold exits / spill calls */
void cold_exit(comp *c, uint32_t *site, int kind, cpu_status st, uint64_t rip, uint64_t aux) {
    if (!comp_grow((void **)&c->cx, &c->cxcap, c->ncx + 1, sizeof *c->cx)) { c->as.full = true; return; }
    c->cx[c->ncx++] = (coldex){ site, (uint8_t)kind, (uint16_t)st, rip, aux };
}
void call_spill(comp *c, cpu_status (*fn)(cpu_ctx *, uint64_t), uint64_t arg) {
    /* helper sees canonical flags */
    set_canon(c);
    c->rip_base_ok = false; /* C call clobbers caller-saved x8 (T7) */
    a_movi(A, 16, (uint64_t)(uintptr_t)fn);
    a_movi(A, 10, arg);
    a_movi(A, 11, c->cur->rip);
    ptrdiff_t d = c->a->s_spill - A->p;
    EM(0x94000000u | ((uint32_t)d & 0x3ffffff));
    a_cbz(A, 1, true, 9, 0);
    cold_exit(c, A->p - 1, 1, CPU_ERR_INTERNAL, c->cur->rip, ~0ull); /* aux=~0: status already in x9 */
}

/* flags */
void set_canon(comp *c) {
    if (c->fk != FK_SUB) { EM(A_CFINV); c->fk = FK_SUB; }
}
static void need_add(comp *c) { /* C = CF */
    if (c->fk == FK_SUB) EM(A_CFINV);
    c->fk = FK_ADD;
}
static const uint8_t cc2arm[16] = { A_VS, A_VC, A_CC, A_CS, A_EQ, A_NE, A_LS, A_HI, A_MI, A_PL, 0, 0, A_LT, A_GE, A_LE, A_GT };
int cond_of(comp *c, unsigned cc) { /* not for P/NP */
    if (c->fk == FK_LOGIC) { if (cc == 6) return A_EQ; if (cc == 7) return A_NE; }
    if (cc == 2 || cc == 3) { if (c->fk == FK_SUB) return cc2arm[cc]; return cc == 2 ? A_CS : A_CC; }
    if ((cc == 6 || cc == 7) && c->fk != FK_SUB) set_canon(c);
    return cc2arm[cc];
}
void pf_to_reg(comp *c, int d) {
    if (c->pf_bit) { a_mov(A, 0, d, R_PF); return; }
    a_rrr_sh(A, I_EOR, 0, d, R_PF, R_PF, SH_LSR, 4);
    a_rrr_sh(A, I_EOR, 0, d, d, d, SH_LSR, 2);
    a_rrr_sh(A, I_EOR, 0, d, d, d, SH_LSR, 1);
    a_ubfx(A, 0, d, d, 0, 1);
}
static bool lv(comp *c, int f) { return (c->live & f) != 0; }
static void set_pf(comp *c, int reg) {
    if (lv(c, FL_P)) { if (reg != R_PF) a_mov(A, 0, R_PF, reg); c->pf_bit = false; }
}
/* N,Z from result (size bytes), C=V=0 */
static void tst_res(comp *c, int r, int size) {
    if (lv(c, FL_NZCV)) {
        if (size >= 4) a_rrr(A, I_ANDS, size == 8, XZR, r, r);
        else a_rrr_sh(A, I_ADDS, 0, XZR, XZR, r, SH_LSL, 32 - 8 * size);
    }
    c->fk = FK_LOGIC;
    set_pf(c, r);
}
static void ins_c(comp *c, int reg, int bit) { a_rmif(A, reg, (bit - 1) & 63, 2); c->fk = FK_ADD; }

/* operands */
static int raw(const x86_operand *o) { return H(o->reg); }
void wr_gpr(comp *c, const x86_operand *o, int reg) {
    int d = raw(o);
    switch (o->size) {
    case 8: if (d != reg) a_mov(A, 1, d, reg); break;
    case 4: a_mov(A, 0, d, reg); break;
    case 2: EM(0xB3403C00u | (uint32_t)(reg << 5 | d)); break; /* BFI x,#0,#16: W form would clear the top half */
    default: break;
    }
    if (o->size == 1) EM(0xB3401C00u | (o->high8 ? (uint32_t)((64 - 8) << 16) : 0) | (uint32_t)(reg << 5 | d)); /* BFI x,#0|8,#8 */
}
/* value in a register; bits above size are unspecified for GPR operands, zero for memory */
static int rd(comp *c, const x86_insn *in, const x86_operand *o, int tmp) {
    switch (o->kind) {
    case O_GPR:
        if (o->high8) { a_ubfx(A, 0, tmp, raw(o), 8, 8); return tmp; }
        return raw(o);
    case O_MEM: load_int(c, in, o->size, tmp); return tmp;
    case O_IMM: a_movi(A, tmp, in->opsize == 8 ? (uint64_t)in->imm : in->opsize == 4 ? (uint32_t)in->imm : in->opsize == 2 ? (uint16_t)in->imm : (uint8_t)in->imm); return tmp;
    default: c->bad = true; return tmp;
    }
}
/* as rd, but guaranteed zero-extended for size<4 */
static int rdz(comp *c, const x86_insn *in, const x86_operand *o, int tmp) {
    int r = rd(c, in, o, tmp);
    if (o->kind == O_GPR && o->size < 4 && !o->high8) { a_ubfx(A, 0, tmp, r, 0, 8 * o->size); return tmp; }
    return r;
}
static int dst_reg(const x86_operand *o, int tmp) { return o->kind == O_GPR && o->size >= 4 ? raw(o) : tmp; }
static void wr(comp *c, const x86_insn *in, const x86_operand *o, int reg) {
    if (o->kind == O_MEM) store_int(c, in, o->size, reg); else wr_gpr(c, o, reg);
}

/* RMW helper: if operand 0 is memory, materialise EA in T_EA2-safe register and load; returns value reg */
static int rmw_begin(comp *c, const x86_insn *in, int tmp, int *ea) {
    const x86_operand *o = &in->o[0];
    if (o->kind != O_MEM) { *ea = -1; return rd(c, in, o, tmp); }
    int e = addr_ea(c, in);
    *ea = e;
    ldst_at(c, e, o->size, true, tmp);
    return tmp;
}
static void rmw_end(comp *c, const x86_insn *in, int ea, int reg) {
    if (ea >= 0) ldst_at(c, ea, in->o[0].size, false, reg); else wr_gpr(c, &in->o[0], reg);
}

/* ALU */
static bool imm_operand(const x86_insn *in, uint64_t *v) {
    if (in->o[1].kind != O_IMM) return false;
    *v = in->opsize == 8 ? (uint64_t)in->imm : in->opsize == 4 ? (uint32_t)in->imm : in->opsize == 2 ? (uint16_t)in->imm : (uint8_t)in->imm;
    return true;
}
static void add_flags_only(comp *c, bool sub, int sz, int a, int b) { /* flags of a +/- b (any size) */
    if (!lv(c, FL_ALL)) return;
    int res = lv(c, FL_P) ? R_PF : XZR;
    if (sz >= 4) a_rrr(A, sub ? I_SUBS : I_ADDS, sz == 8, res, a, b);
    else {
        int s = 32 - 8 * sz;
        a_lsl_i(A, 0, T2, a, s);
        a_rrr_sh(A, sub ? I_SUBS : I_ADDS, 0, res, T2, b, SH_LSL, s);
        if (res == R_PF) a_lsr_i(A, 0, R_PF, R_PF, s);
    }
    if (res == R_PF) c->pf_bit = false;
    c->fk = sub ? FK_SUB : FK_ADD;
}
static bool lower_alu(comp *c, const x86_insn *in) {
    const x86_operand *d = &in->o[0], *s = &in->o[1];
    int sz = in->opsize, x = sz == 8;
    bool isadd = in->op == X_ADD, issub = in->op == X_SUB, cmp = in->op == X_CMP, test = in->op == X_TEST;
    bool arith = isadd || issub || cmp, fl = lv(c, FL_ALL), nzcv = lv(c, FL_NZCV) || (arith && lv(c, FL_P));
    uint64_t imm = 0;
    bool isimm = imm_operand(in, &imm);
    /* zero idioms */
    if ((in->op == X_XOR || issub) && d->kind == O_GPR && s->kind == O_GPR && d->reg == s->reg && d->high8 == s->high8 && sz >= 4) {
        a_movi32(A, raw(d), 0);
        if (nzcv) { a_rrr(A, I_ADDS, 0, XZR, XZR, XZR); c->fk = FK_LOGIC; }
        if (lv(c, FL_P)) { a_movi32(A, R_PF, 0); c->pf_bit = false; }
        return true;
    }
    int ea = -1, a, b = -1;
    if (cmp || test) {
        if (!fl) { if (d->kind == O_MEM || s->kind == O_MEM) { (void)rd(c, in, d->kind == O_MEM ? d : s, T_D); } return true; }
        a = rd(c, in, d, T_D);
    } else a = rmw_begin(c, in, T_D, &ea);
    int dr = cmp || test ? (lv(c, FL_P) ? R_PF : XZR) : ea >= 0 ? T2 : dst_reg(d, T2);
    if (arith) {
        bool sub = !isadd;
        if (sz >= 4) {
            uint64_t neg = x ? (uint64_t)-(int64_t)imm : (uint32_t)-(int32_t)(uint32_t)imm;
            if (isimm && a_addsub_imm_ok(imm)) a_addsub_imm(A, x, sub, nzcv, dr, a, (uint32_t)imm);
            else if (isimm && a_addsub_imm_ok(neg) && neg && imm != (x ? 1ull << 63 : 1ull << 31)) {
                /* a - imm == a + neg: identical N,Z,C,V for neg != 0, INT_MIN */
                a_addsub_imm(A, x, !sub, nzcv, dr, a, (uint32_t)neg);
            } else {
                b = rd(c, in, s, T_S);
                a_rrr(A, nzcv ? (sub ? I_SUBS : I_ADDS) : (sub ? I_SUB : I_ADD), x, dr, a, b);
            }
            if (nzcv) c->fk = sub ? FK_SUB : FK_ADD;
        } else {
            int sh = 32 - 8 * sz;
            if (cmp && isimm && imm == 0) { tst_res(c, a, sz); return true; }
            bool zx = (d->kind == O_MEM || d->high8);
            if (cmp && !(c->live & ~(FL_Z | FL_C)) && isimm && a_addsub_imm_ok(imm)) {
                a = zx ? a : (a_ubfx(A, 0, T_D, a, 0, 8 * sz), T_D);
                a_addsub_imm(A, 0, true, true, XZR, a, (uint32_t)imm);
                c->fk = FK_SUB;
                return true;
            }
            if (isimm) { a_movi32(A, T_S, (uint32_t)imm); b = T_S; } else b = rd(c, in, s, T_S);
            if (!fl) a_rrr(A, sub ? I_SUB : I_ADD, 0, T2, a, b);
            else {
                a_lsl_i(A, 0, T2, a, sh);
                a_rrr_sh(A, sub ? I_SUBS : I_ADDS, 0, T2, T2, b, SH_LSL, sh);
                c->fk = sub ? FK_SUB : FK_ADD;
                if (!cmp || lv(c, FL_P)) a_lsr_i(A, 0, T2, T2, sh);
            }
            dr = T2;
        }
        if (cmp) { if (sz < 4) set_pf(c, T2); else if (lv(c, FL_P)) c->pf_bit = false; return true; }
        if (sz >= 4 && d->kind == O_GPR) { set_pf(c, dr); return true; }
        /* store after PF capture: T2 unchanged by rmw_end */
        set_pf(c, dr);
        rmw_end(c, in, ea, dr);
        return true;
    }
    /* logic */
    uint32_t base = in->op == X_OR ? I_ORR : in->op == X_XOR ? I_EOR : I_AND;
    uint32_t ibase = in->op == X_OR ? 0x32000000u : in->op == X_XOR ? 0x52000000u : 0x12000000u, enc;
    bool andlike = base == I_AND;
    if (sz >= 4) {
        bool flagged = false, same = !isimm && s->kind == O_GPR && d->kind == O_GPR && s->reg == d->reg;
        if (andlike && nzcv) { base = I_ANDS; ibase = 0x72000000u; flagged = true; }
        if (isimm && imm == 0 && andlike && !test) { a_movi32(A, dr, 0); if (flagged) a_rrr(A, I_ANDS, 0, XZR, XZR, XZR); }
        else if (isimm && a_logimm(imm, x, &enc) && (flagged || dr != XZR)) a_and_imm(A, x, ibase, dr, a, enc);
        else { b = same ? a : rd(c, in, s, T_S); a_rrr(A, base, x, dr, a, b); }
        if (flagged) c->fk = FK_LOGIC;
        else if (nzcv) { a_rrr(A, I_ANDS, x, XZR, dr, dr); c->fk = FK_LOGIC; }
        if (test) { if (lv(c, FL_P)) c->pf_bit = false; return true; }
        set_pf(c, dr);
        if (d->kind != O_GPR) rmw_end(c, in, ea, dr);
        return true;
    }
    if (isimm && a_logimm(imm, 0, &enc)) {
        if (test && !lv(c, FL_P) && (!lv(c, FL_S) || !(imm >> (8 * sz - 1)))) {
            a_and_imm(A, 0, 0x72000000u, XZR, a, enc); c->fk = FK_LOGIC; return true;
        }
        a_and_imm(A, 0, ibase, T2, a, enc);
    } else if (isimm && imm == 0) { if (andlike) a_movi32(A, T2, 0); else a_mov(A, 0, T2, a); }
    else {
        b = !isimm && s->kind == O_GPR && d->kind == O_GPR && s->reg == d->reg && s->high8 == d->high8 ? a : rd(c, in, s, T_S);
        if (test && a == b) { tst_res(c, a, sz); return true; }
        a_rrr(A, base, 0, T2, a, b);
    }
    if (fl) tst_res(c, T2, sz);
    if (!test) rmw_end(c, in, ea, T2);
    return true;
}
static void lower_adcsbb(comp *c, const x86_insn *in) {
    int sz = in->opsize, x = sz == 8, ea;
    bool sbb = in->op == X_SBB;
    if (sbb) set_canon(c); else need_add(c);
    int a = rmw_begin(c, in, T_D, &ea), b;
    uint64_t imm;
    if (imm_operand(in, &imm)) { a_movi(A, T_S, imm); b = T_S; } else b = rd(c, in, &in->o[1], T_S);
    if (sz >= 4) {
        int dr = ea >= 0 ? T2 : dst_reg(&in->o[0], T2);
        a_rrr(A, sbb ? I_SBCS : I_ADCS, x, dr, a, b);
        set_pf(c, dr);
        c->fk = sbb ? FK_SUB : FK_ADD;
        if (ea >= 0 || dr == T2) rmw_end(c, in, ea, dr);
        return;
    }
    int sh = 32 - 8 * sz;
    a_lsl_i(A, 0, T2, a, sh); a_lsl_i(A, 0, T3, b, sh);
    if (!sbb) { uint32_t e; a_logimm((1u << sh) - 1, 0, &e); a_and_imm(A, 0, 0x32000000u, T2, T2, e); }
    a_rrr(A, sbb ? I_SBCS : I_ADCS, 0, T2, T2, T3);
    a_lsr_i(A, 0, T2, T2, sh);
    c->fk = sbb ? FK_SUB : FK_ADD;
    if (lv(c, FL_NZCV)) {
        a_cset(A, T3, A_VS);
        EM((sz == 1 ? 0x3A00080Du : 0x3A00480Du) | (uint32_t)T2 << 5); /* SETF8/16 (keeps C) */
        a_rmif(A, T3, 0, 1);
    }
    set_pf(c, T2);
    rmw_end(c, in, ea, T2);
}
/* shifts */
static void shift_flags(comp *c, int op, int sz, int src, int res, int n) { /* constant n>0 */
    int bits = 8 * sz;
    if (!lv(c, FL_ALL)) return;
    if (lv(c, FL_NZCV)) {
        tst_res(c, res, sz);
        if (lv(c, FL_C)) {
            int bit = op == X_SHL ? bits - n : n - 1;
            if (op == X_SAR && bit >= bits) bit = bits - 1;
            if (bit < 0 || bit >= bits) { if (op != X_SAR) { a_movi32(A, T4, 0); ins_c(c, T4, 0); } }
            else ins_c(c, src, bit);
        }
        if (lv(c, FL_O) && n == 1) {
            if (op == X_SHL) { a_rrr_sh(A, I_EOR, 1, T4, src, src, SH_LSL, 1); a_rmif(A, T4, bits - 1, 1); } /* MSB(res)^CF = b[n-1]^b[n-2] */
            else if (op == X_SHR) a_rmif(A, src, bits - 1, 1);
        }
        if (!lv(c, FL_C)) c->fk = FK_LOGIC; else if (c->fk != FK_ADD) c->fk = FK_LOGIC;
    } else set_pf(c, res);
}
static bool lower_shift(comp *c, const x86_insn *in) {
    const x86_operand *o = &in->o[0];
    int sz = in->opsize, x = sz == 8, bits = 8 * sz, op = in->op, ea;
    bool rot = op == X_ROL || op == X_ROR;
    if (in->o[1].kind == O_IMM) {
        int n = (int)in->imm & (x ? 63 : 31);
        if (!n) {
            if (o->kind == O_GPR && sz == 4) a_mov(A, 0, raw(o), raw(o)); /* 32-bit dest still zero-extends */
            return true;
        }
        int a = rmw_begin(c, in, T_D, &ea), dr;
        if (sz >= 4) {
            dr = ea >= 0 ? T2 : dst_reg(o, T2);
            int src = a;
            if (lv(c, FL_ALL) && dr == a) { a_mov(A, 1, T3, a); src = T3; }
            if (op == X_SHL) a_lsl_i(A, x, dr, a, n);
            else if (op == X_SHR) a_lsr_i(A, x, dr, a, n);
            else if (op == X_SAR) a_asr_i(A, x, dr, a, n);
            else a_extr(A, x, dr, a, a, op == X_ROR ? n : bits - n);
            if (!rot) shift_flags(c, op, sz, src, dr, n);
        } else {
            dr = T2;
            int src = T3;
            if (op == X_SAR) a_sbfx(A, 0, T3, a, 0, bits); else a_ubfx(A, 0, T3, a, 0, bits);
            if (op == X_SHL) a_lsl_i(A, 0, T2, T3, n);
            else if (op == X_SHR) a_lsr_i(A, 0, T2, T3, n);
            else if (op == X_SAR) a_asr_i(A, 0, T2, T3, n);
            else {
                if (sz == 1) a_rrr_sh(A, I_ORR, 0, T3, T3, T3, SH_LSL, 8);
                a_rrr_sh(A, I_ORR, 0, T3, T3, T3, SH_LSL, 16);
                int k = op == X_ROR ? n & (bits - 1) : (bits - (n & (bits - 1))) & (bits - 1);
                a_extr(A, 0, T2, T3, T3, k);
            }
            if (!rot) shift_flags(c, op, sz, src, T2, n);
        }
        if (rot) {
            int msb = bits - 1;
            if (lv(c, FL_C)) ins_c(c, dr, op == X_ROL ? 0 : msb);
            if (lv(c, FL_O) && n == 1) {
                if (op == X_ROL) a_rrr_sh(A, I_EOR, 1, T4, dr, dr, SH_LSR, msb); /* msb ^ lsb in bit0 */
                else a_rrr_sh(A, I_EOR, 1, T4, dr, dr, SH_LSL, 1), a_lsr_i(A, 1, T4, T4, msb);
                a_rmif(A, T4, 0, 1);
            }
        }
        if (ea >= 0 || sz < 4) rmw_end(c, in, ea, dr);
        return true;
    }
    /* variable count in CL */
    bool fl = lv(c, FL_ALL);
    if (fl) set_canon(c);
    int cnt = H(CPU_RCX);
    a_ubfx(A, 0, T5, cnt, 0, x ? 6 : 5);
    int a = rmw_begin(c, in, T_D, &ea);
    int src = T3;
    if (sz >= 4) a_mov(A, x, T3, a);
    else if (op == X_SAR) a_sbfx(A, 0, T3, a, 0, bits);
    else a_ubfx(A, 0, T3, a, 0, bits);
    if (rot && sz < 4) {
        if (sz == 1) a_rrr_sh(A, I_ORR, 0, T3, T3, T3, SH_LSL, 8);
        a_rrr_sh(A, I_ORR, 0, T3, T3, T3, SH_LSL, 16);
    }
    if (op == X_ROL) { a_rrr(A, I_SUB, 0, T4, XZR, T5); a_rrr(A, I_RORV, x, T2, T3, T4); }
    else a_rrr(A, op == X_SHL ? I_LSLV : op == X_SHR ? I_LSRV : op == X_SAR ? I_ASRV : I_RORV, x, T2, T3, T5);
    if (fl) {
        uint32_t *skip = A->p;
        a_cbz(A, 0, false, T5, 0);
        if (!rot) {
            tst_res(c, T2, sz);
            if (lv(c, FL_C)) {
                if (op == X_SHL) { a_movi32(A, T4, (uint32_t)bits); a_rrr(A, I_SUB, 0, T4, T4, T5); } else a_addsub_imm(A, 0, true, false, T4, T5, 1);
                a_rrr(A, I_LSRV, 1, T4, src, T4); /* shl with n>bits: huge count masks; CF undefined there */
                ins_c(c, T4, 0);
            } else c->fk = FK_ADD;
            if (lv(c, FL_O)) { /* same formula as n==1 (undefined otherwise) */
                if (op == X_SHL) { a_rrr_sh(A, I_EOR, 1, T4, src, src, SH_LSL, 1); a_rmif(A, T4, bits - 1, 1); }
                else if (op == X_SHR) a_rmif(A, src, bits - 1, 1);
            }
            if (lv(c, FL_NZCV)) EM(A_CFINV); /* back to canonical so both paths agree */
            c->fk = FK_SUB;
        } else {
            int msb = bits - 1;
            if (lv(c, FL_C)) { ins_c(c, T2, op == X_ROL ? 0 : msb); EM(A_CFINV); c->fk = FK_SUB; }
            if (lv(c, FL_O)) {
                if (op == X_ROL) { a_ubfx(A, 1, T4, T2, 0, bits == 64 ? 64 : bits); a_rrr_sh(A, I_EOR, 1, T4, T4, T4, SH_LSR, msb); }
                else { a_rrr_sh(A, I_EOR, 1, T4, T2, T2, SH_LSL, 1); a_lsr_i(A, 1, T4, T4, msb); }
                a_rmif(A, T4, 0, 1);
            }
        }
        *skip |= ((uint32_t)(A->p - skip) & 0x7ffff) << 5;
        if (lv(c, FL_P)) c->pf_bit = false;
    }
    if (sz == 4 && ea < 0) { a_mov(A, 0, raw(o), T2); return true; }
    rmw_end(c, in, ea, T2);
    return true;
}
static bool lower_shxd(comp *c, const x86_insn *in) {
    int sz = in->opsize, x = sz == 8, bits = 8 * sz, ea;
    if (sz < 4) { /* 16-bit, immediate only: work on the 32-bit concatenation */
        int n = (int)in->imm & 31, e2;
        if (in->o[2].kind != O_IMM || n > 15) return false;
        if (!n) return true;
        bool l = in->op == X_SHLD;
        int a = rmw_begin(c, in, T_D, &e2);
        a_ubfx(A, 0, T3, a, 0, 16);
        if (l) { a_ubfx(A, 0, T2, raw(&in->o[1]), 0, 16); a_rrr_sh(A, I_ORR, 0, T2, T2, T3, SH_LSL, 16); a_lsr_i(A, 0, T2, T2, 16 - n); }
        else { a_rrr_sh(A, I_ORR, 0, T2, T3, raw(&in->o[1]), SH_LSL, 16); a_lsr_i(A, 0, T2, T2, n); }
        if (lv(c, FL_ALL)) {
            tst_res(c, T2, 2);
            if (lv(c, FL_C)) ins_c(c, T3, l ? 16 - n : n - 1);
            if (lv(c, FL_O)) { a_rrr(A, I_EOR, 1, T4, T3, T2); a_rmif(A, T4, 15, 1); }
        }
        rmw_end(c, in, e2, T2);
        return true;
    }
    bool left = in->op == X_SHLD;
    if (in->o[2].kind == O_IMM) {
        int n = (int)in->imm & (bits - 1);
        if (!n) { if (sz == 4 && in->o[0].kind == O_GPR) a_mov(A, 0, raw(&in->o[0]), raw(&in->o[0])); return true; }
        int a = rmw_begin(c, in, T_D, &ea), b = raw(&in->o[1]);
        a_mov(A, 1, T3, a);
        if (left) a_extr(A, x, T2, a, b, bits - n); else a_extr(A, x, T2, b, a, n);
        if (lv(c, FL_ALL)) {
            tst_res(c, T2, sz);
            if (lv(c, FL_C)) ins_c(c, T3, left ? bits - n : n - 1);
            if (lv(c, FL_O)) { a_rrr(A, I_EOR, 1, T4, T3, T2); a_rmif(A, T4, bits - 1, 1); }
        }
        rmw_end(c, in, ea, T2);
        return true;
    }
    if (lv(c, FL_ALL)) set_canon(c);
    a_ubfx(A, 0, T5, H(CPU_RCX), 0, x ? 6 : 5);
    int a = rmw_begin(c, in, T_D, &ea), b = raw(&in->o[1]);
    a_mov(A, x, T3, a);
    a_rrr(A, I_ORN, 0, T4, XZR, T5);                /* ~n : (bits-1-n) mod bits */
    if (left) { a_lsr_i(A, x, T2, b, 1); a_rrr(A, I_LSRV, x, T2, T2, T4); a_rrr(A, I_LSLV, x, T6, T3, T5); }
    else { a_lsl_i(A, x, T2, b, 1); a_rrr(A, I_LSLV, x, T2, T2, T4); a_rrr(A, I_LSRV, x, T6, T3, T5); }
    a_rrr(A, I_ORR, x, T2, T2, T6);
    if (lv(c, FL_ALL)) {
        uint32_t *skip = A->p;
        a_cbz(A, 0, false, T5, 0);
        tst_res(c, T2, sz);
        if (lv(c, FL_C)) {
            if (left) { a_movi32(A, T4, (uint32_t)bits); a_rrr(A, I_SUB, 0, T4, T4, T5); } else a_addsub_imm(A, 0, true, false, T4, T5, 1);
            a_rrr(A, I_LSRV, 1, T4, T3, T4); ins_c(c, T4, 0);
        }
        if (lv(c, FL_O)) { a_rrr(A, I_EOR, 1, T4, T3, T2); a_rmif(A, T4, bits - 1, 1); }
        if (lv(c, FL_NZCV)) EM(A_CFINV);
        c->fk = FK_SUB;
        *skip |= ((uint32_t)(A->p - skip) & 0x7ffff) << 5;
    }
    rmw_end(c, in, ea, T2);
    return true;
}
/* bit test */
static bool lower_bt(comp *c, const x86_insn *in) {
    const x86_operand *d = &in->o[0], *s = &in->o[1];
    int sz = in->opsize, x = sz == 8, bits = 8 * sz;
    bool mod = in->op != X_BT;
    int idx, ea = -1, a;
    if (d->kind == O_MEM) {
        ea = addr_ea(c, in);
        if (s->kind == O_GPR) { /* bit-string addressing */
            if (sz == 2) a_sbfx(A, 1, T2, raw(s), 4, 12); else a_sbfx(A, 1, T2, raw(s), x ? 6 : 5, x ? 58 : 27);
            a_rrr_sh(A, I_ADD, 1, T_EA, ea, T2, SH_LSL, lg(sz));
            ea = T_EA;
        }
    }
    if (s->kind == O_IMM) idx = -1; else { a_ubfx(A, 0, T5, raw(s), 0, x ? 6 : sz == 4 ? 5 : 4); idx = T5; }
    int n = (int)in->imm & (bits - 1);
    if (mod) {
        if (idx < 0) a_movi(A, T3, 1ull << n); else { a_movi32(A, T3, 1); a_rrr(A, I_LSLV, x, T3, T3, idx); }
    }
    if (in->lock) {
        static const uint32_t ops[3] = { 0x38E03000u /*set*/, 0x38E01000u /*clr*/, 0x38E02000u /*eor*/ };
        EM(ops[in->op == X_BTS ? 0 : in->op == X_BTR ? 1 : 2] | (uint32_t)lg(sz) << 30 | (uint32_t)(T3 << 16 | ea << 5 | T_D));
        a = T_D;
    } else if (ea >= 0) { ldst_at(c, ea, sz, true, T_D); a = T_D; }
    else a = raw(d);
    if (lv(c, FL_C)) {
        if (idx < 0) ins_c(c, a, n);
        else { a_rrr(A, I_LSRV, 1, T4, a, idx); ins_c(c, T4, 0); }
    }
    if (mod && !in->lock) {
        int dr = ea >= 0 ? T2 : dst_reg(d, T2);
        a_rrr(A, in->op == X_BTS ? I_ORR : in->op == X_BTR ? I_BIC : I_EOR, x, dr, a, T3);
        if (ea >= 0 || sz == 2) rmw_end(c, in, ea, dr);
    }
    return true;
}
/* atomics */
static void lse(comp *c, uint32_t opc, int sz, int rs, int rt, int rn) { EM(opc | (uint32_t)lg(sz) << 30 | (uint32_t)(rs << 16 | rn << 5 | rt)); }
static bool lower_locked(comp *c, const x86_insn *in) {
    int sz = in->opsize, x = sz == 8, ea = addr_ea(c, in), s;
    uint64_t imm;
    switch (in->op) {
    case X_ADD: case X_SUB: case X_AND: case X_OR: case X_XOR: case X_XADD: case X_XCHG:
        if (imm_operand(in, &imm)) { a_movi(A, T_S, imm); s = T_S; }
        else { const x86_operand *o = &in->o[1]; s = raw(o); if (o->high8) { a_ubfx(A, 0, T_S, s, 8, 8); s = T_S; } }
        break;
    case X_INC: case X_DEC: a_movi(A, T_S, 1); s = T_S; break;
    case X_NOT: a_movi(A, T_S, ~0ull); s = T_S; break;
    default: return false;
    }
    switch (in->op) {
    case X_ADD: case X_XADD:
        lse(c, 0x38E00000u, sz, s, T_D, ea);
        add_flags_only(c, false, sz, T_D, s);
        if (in->op == X_XADD) wr_gpr(c, &in->o[1], T_D);
        break;
    case X_SUB: a_rrr(A, I_SUB, 1, T2, XZR, s); lse(c, 0x38E00000u, sz, T2, T_D, ea); add_flags_only(c, true, sz, T_D, s); break;
    case X_INC: case X_DEC: {
        bool dec = in->op == X_DEC;
        if (dec) a_rrr(A, I_SUB, 1, T2, XZR, s);
        lse(c, 0x38E00000u, sz, dec ? T2 : s, T_D, ea);
        bool keep = lv(c, FL_C);
        if (keep) { a_cset(A, T3, c->fk == FK_SUB ? A_CC : A_CS); }
        add_flags_only(c, dec, sz, T_D, s);
        if (keep) ins_c(c, T3, 0);
        break;
    }
    case X_AND: a_rrr(A, I_ORN, 1, T2, XZR, s); lse(c, 0x38E01000u, sz, T2, T_D, ea); if (lv(c, FL_ALL)) { a_rrr(A, I_AND, x, T2, T_D, s); tst_res(c, T2, sz); } break;
    case X_OR: lse(c, 0x38E03000u, sz, s, T_D, ea); if (lv(c, FL_ALL)) { a_rrr(A, I_ORR, x, T2, T_D, s); tst_res(c, T2, sz); } break;
    case X_XOR: lse(c, 0x38E02000u, sz, s, T_D, ea); if (lv(c, FL_ALL)) { a_rrr(A, I_EOR, x, T2, T_D, s); tst_res(c, T2, sz); } break;
    case X_NOT: lse(c, 0x38E02000u, sz, s, T_D, ea); break;
    case X_XCHG: lse(c, 0x38E08000u, sz, s, T_D, ea); wr_gpr(c, &in->o[1], T_D); break;
    default: return false;
    }
    return true;
}
/* A LOCK operation is a full barrier. The acquire-release atomics are one when they store. A comparison that fails stores nothing: then
 * only its acquire is left, which an ordered store before it would still respect, a plain one not. */
static void hw_fence(comp *c) { if (c->a->cfg.tso == CPU_TSO_HW) EM(A_DMB_ISH); }
static void lower_cmpxchg(comp *c, const x86_insn *in) {
    int sz = in->opsize, x = sz == 8, rax = H(CPU_RAX);
    const x86_operand *d = &in->o[0], *s = &in->o[1];
    int src = raw(s);
    if (s->high8) { a_ubfx(A, 0, T_S, src, 8, 8); src = T_S; }
    if (d->kind == O_MEM) {
        int ea = addr_ea(c, in);
        a_mov(A, 1, T_D, rax);
        if (in->lock) { hw_fence(c); EM(0x08E0FC00u | (uint32_t)lg(sz) << 30 | (uint32_t)(T_D << 16 | ea << 5 | src)); } /* CASAL */
        else { /* unlocked: load, compare, store selected value */
            ldst_at(c, ea, sz, true, T_D);
            add_flags_only(c, true, sz, rax, T_D);
            if (!lv(c, FL_ALL)) { c->live |= FL_Z; add_flags_only(c, true, sz, rax, T_D); c->live &= (uint8_t)~FL_Z; }
            a_csel(A, x, T3, src, T_D, A_EQ);
            ldst_at(c, ea, sz, false, T3);
            if (sz >= 4) a_csel(A, 1, rax, rax, T_D, A_EQ); else wr_gpr(c, &(x86_operand){ O_GPR, 0, (uint8_t)sz, 0 }, T_D);
            c->fk = FK_SUB;
            return;
        }
        uint8_t sv = c->live;
        c->live |= FL_Z;
        add_flags_only(c, true, sz, rax, T_D);
        c->live = sv;
        if (sz >= 4) a_csel(A, 1, rax, rax, T_D, A_EQ);
        else wr_gpr(c, &(x86_operand){ O_GPR, 0, (uint8_t)sz, 0 }, T_D);
        return;
    }
    /* register destination */
    int a = raw(d);
    if (d->high8) a_ubfx(A, 0, T_D, a, 8, 8); else if (sz < 4) a_ubfx(A, 0, T_D, a, 0, 8 * sz); else a_mov(A, x, T_D, a);
    uint8_t sv = c->live;
    c->live |= FL_Z;
    add_flags_only(c, true, sz, rax, T_D);
    c->live = sv;
    a_csel(A, 1, T3, src, T_D, A_EQ);
    if (sz >= 4) a_csel(A, 1, rax, rax, T_D, A_EQ); else wr_gpr(c, &(x86_operand){ O_GPR, 0, (uint8_t)sz, 0 }, T_D);
    if (sz == 4) a_csel(A, 1, a, T3, a, A_EQ); else wr_gpr(c, d, T3);
    if (sz == 4) a_mov(A, 0, a, a);
}
static void lower_cmpxchg16b(comp *c, const x86_insn *in) {
    int ea = addr_ea(c, in), rax = H(CPU_RAX), rdx = H(CPU_RDX);
    uint32_t e;
    a_logimm(15, 1, &e);
    a_and_imm(A, 1, 0x12000000u, T4, ea, e);
    a_cbz(A, 1, true, T4, 0);
    cold_exit(c, A->p - 1, 1, CPU_ERR_MISALIGNED, in->rip, 16);
    a_mov(A, 1, 10, rax); a_mov(A, 1, 11, rdx);
    a_mov(A, 1, 12, H(CPU_RBX)); a_mov(A, 1, 13, H(CPU_RCX));
    hw_fence(c);
    EM(0x4860FC00u | (10u << 16) | (uint32_t)(ea << 5) | 12u); /* CASPAL x10,x11,x12,x13,[ea] */
    if (lv(c, FL_ALL)) {
        a_rrr(A, I_EOR, 1, 14, 10, rax); a_rrr(A, I_EOR, 1, 15, 11, rdx);
        a_rrr(A, I_ORR, 1, 14, 14, 15);
        if (c->live & (FL_C | FL_S | FL_O)) {
            EM(A_CLZ(1, 15, 14)); a_lsr_i(A, 1, 15, 15, 6); a_rmif(A, 15, 62, 4);
        } else if (lv(c, FL_Z)) { a_addsub_imm(A, 1, true, true, XZR, 14, 0); c->fk = FK_SUB; }
    }
    a_mov(A, 1, rax, 10); a_mov(A, 1, rdx, 11); /* equal to the old values on success */
}
static void lower_cmpxchg8b(comp *c, const x86_insn *in) {
    int ea = addr_ea(c, in), rax = H(CPU_RAX), rdx = H(CPU_RDX);
    a_mov(A, 0, 10, rax); a_rrr_sh(A, I_ORR, 1, 10, 10, rdx, SH_LSL, 32);
    a_mov(A, 0, 12, H(CPU_RBX)); a_rrr_sh(A, I_ORR, 1, 12, 12, H(CPU_RCX), SH_LSL, 32);
    a_mov(A, 1, 14, 10);
    hw_fence(c);
    EM(0xC8E0FC00u | (10u << 16) | (uint32_t)(ea << 5) | 12u);
    a_rrr(A, I_EOR, 1, 14, 14, 10);
    EM(A_CLZ(1, 15, 14)); a_lsr_i(A, 1, 15, 15, 6);
    if (lv(c, FL_Z)) a_rmif(A, 15, 62, 4);
    /* write EDX:EAX only on failure */
    uint32_t *sk = A->p;
    a_cbz(A, 1, true, 15, 0);
    a_mov(A, 0, rax, 10); a_lsr_i(A, 1, rdx, 10, 32);
    *sk |= ((uint32_t)(A->p - sk) & 0x7ffff) << 5;
}
/* mul / div */
static void of_cf_from(comp *c, int cc) { /* CF=OF=(cond cc) */
    if (lv(c, FL_C | FL_O)) { a_csetm(A, 1, T4, cc); a_rmif(A, T4, 0, 3); c->fk = FK_ADD; }
}
static bool lower_mul(comp *c, const x86_insn *in) {
    int sz = in->opsize, rax = H(CPU_RAX), rdx = H(CPU_RDX);
    bool f = lv(c, FL_C | FL_O);
    if (in->op == X_IMUL2) {
        const x86_operand *d = &in->o[0], *s1 = in->nops == 3 ? &in->o[1] : &in->o[0], *s2 = in->nops == 3 ? &in->o[2] : &in->o[1];
        int a = rd(c, in, s1, T_D), b = rd(c, in, s2, T_S);
        if (sz == 8) {
            if (f) { EM(0x9B407C00u | (uint32_t)(b << 16 | a << 5 | T3)); }
            a_madd(A, 1, f ? T2 : raw(d), a, b, XZR);
            if (f) { a_rrr_sh(A, I_SUBS, 1, XZR, T3, T2, SH_ASR, 63); of_cf_from(c, A_NE); a_mov(A, 1, raw(d), T2); }
        } else if (sz == 4) {
            if (f) {
                EM(0x9B207C00u | (uint32_t)(b << 16 | a << 5 | T2)); /* SMULL */
                EM(0xEB20C000u | (uint32_t)(T2 << 16 | T2 << 5 | 31)); /* cmp x,w,sxtw */
                of_cf_from(c, A_NE);
                a_mov(A, 0, raw(d), T2);
            } else a_madd(A, 0, raw(d), a, b, XZR);
        } else {
            a_sbfx(A, 0, T2, a, 0, 16); a_sbfx(A, 0, T3, b, 0, 16);
            a_madd(A, 0, T2, T2, T3, XZR);
            if (f) { EM(0x6B20A000u | (uint32_t)(T2 << 16 | T2 << 5 | 31)); of_cf_from(c, A_NE); } /* cmp w,w,sxth */
            wr_gpr(c, d, T2);
        }
        set_pf(c, raw(d));
        return true;
    }
    bool sg = in->op == X_IMUL;
    int a = rd(c, in, &in->o[0], T_S);
    if (sz == 8) {
        EM((sg ? 0x9B407C00u : 0x9BC07C00u) | (uint32_t)(a << 16 | rax << 5 | T3));
        a_madd(A, 1, T2, rax, a, XZR);
        a_mov(A, 1, rax, T2); a_mov(A, 1, rdx, T3);
        if (f) { if (sg) a_rrr_sh(A, I_SUBS, 1, XZR, T3, T2, SH_ASR, 63); else a_addsub_imm(A, 1, true, true, XZR, T3, 0); of_cf_from(c, A_NE); }
    } else if (sz == 4) {
        EM((sg ? 0x9B207C00u : 0x9BA07C00u) | (uint32_t)(a << 16 | rax << 5 | T2));
        a_mov(A, 0, rax, T2); a_lsr_i(A, 1, rdx, T2, 32);
        if (f) { if (sg) EM(0xEB20C000u | (uint32_t)(T2 << 16 | T2 << 5 | 31)); else a_rrr(A, I_SUBS, 1, XZR, XZR, rdx); of_cf_from(c, A_NE); }
    } else {
        int w = 8 * sz;
        if (sg) { a_sbfx(A, 0, T2, rax, 0, w); a_sbfx(A, 0, T3, a, 0, w); } else { a_ubfx(A, 0, T2, rax, 0, w); a_ubfx(A, 0, T3, a, 0, w); }
        a_madd(A, 0, T2, T2, T3, XZR);
        if (sz == 1) wr_gpr(c, &(x86_operand){ O_GPR, CPU_RAX, 2, 0 }, T2);
        else { a_lsr_i(A, 0, T3, T2, 16); wr_gpr(c, &(x86_operand){ O_GPR, CPU_RAX, 2, 0 }, T2); wr_gpr(c, &(x86_operand){ O_GPR, CPU_RDX, 2, 0 }, T3); }
        if (f) {
            if (sg) { a_sbfx(A, 0, T3, T2, 0, w); a_rrr(A, I_SUBS, 0, XZR, T2, T3); } else { a_lsr_i(A, 0, T3, T2, w); a_addsub_imm(A, 0, true, true, XZR, T3, 0); }
            of_cf_from(c, A_NE);
        }
    }
    set_pf(c, rax);
    return true;
}
static void de_if(comp *c, bool nz, int x, int r) { a_cbz(A, x, nz, r, 0); cold_exit(c, A->p - 1, 1, CPU_ERR_DIVIDE, c->cur->rip, 0); }
static void lower_div(comp *c, const x86_insn *in) { /* flags undefined: host NZCV free */
    int sz = in->opsize, rax = H(CPU_RAX), rdx = H(CPU_RDX);
    bool sg = in->op == X_IDIV;
    int b = rd(c, in, &in->o[0], T_S);
    if (b != T_S) { a_mov(A, 1, T_S, b); b = T_S; }
    c->fk = FK_SUB;
    if (sz == 8) {
        /* fast path: high half is plain extension, else 128-bit helper */
        if (sg) { a_rrr_sh(A, I_EOR, 1, T2, rdx, rax, SH_ASR, 63); } else a_mov(A, 1, T2, rdx);
        de_if(c, false, 1, b);
        uint32_t *slow = A->p;
        a_cbz(A, 1, true, T2, 0);
        a_rrr(A, sg ? I_SDIV : I_UDIV, 1, T3, rax, b);
        if (sg) { /* INT64_MIN / -1 overflows: quotient == dividend == INT64_MIN with b == -1 */
            a_addsub_imm(A, 1, false, true, XZR, b, 1);          /* cmn b,#1 */
            a_csel(A, 1, T4, T3, XZR, A_EQ);
            a_movi(A, T5, 1ull << 63);
            a_rrr(A, I_EOR, 1, T4, T4, T5);
            de_if(c, false, 1, T4);
        }
        EM(0x9B008000u | (uint32_t)(b << 16 | rax << 10 | T3 << 5 | rdx)); /* msub rdx = rax - q*b */
        a_mov(A, 1, rax, T3);
        uint32_t *done = A->p;
        a_b(A, 0);
        *slow |= ((uint32_t)(A->p - slow) & 0x7ffff) << 5;
        a_ldst(A, 8, false, b, R_CTX, CTX(ea), T_EA2);
        call_spill(c, h_div128, sg);
        *done |= (uint32_t)(A->p - done) & 0x3ffffff;
        return;
    }
    if (sz == 4) {
        a_mov(A, 0, T2, rax); a_rrr_sh(A, I_ORR, 1, T2, T2, rdx, SH_LSL, 32);
        if (sg) a_sbfx(A, 1, T3, b, 0, 32); else a_mov(A, 0, T3, b);
    } else if (sz == 2) {
        a_ubfx(A, 0, T2, rax, 0, 16); a_bfi(A, 0, T2, rdx, 16, 16);
        if (sg) { a_sbfx(A, 1, T2, T2, 0, 32); a_sbfx(A, 1, T3, b, 0, 16); } else a_ubfx(A, 0, T3, b, 0, 16);
    } else {
        if (sg) { a_sbfx(A, 1, T2, rax, 0, 16); a_sbfx(A, 1, T3, b, 0, 8); } else { a_ubfx(A, 0, T2, rax, 0, 16); a_ubfx(A, 0, T3, b, 0, 8); }
    }
    de_if(c, false, 1, T3);
    a_rrr(A, sg ? I_SDIV : I_UDIV, 1, T4, T2, T3);
    int w = 8 * sz;
    if (sg) { a_sbfx(A, 1, T5, T4, 0, w); a_rrr(A, I_EOR, 1, T5, T5, T4); } else a_lsr_i(A, 1, T5, T4, w);
    de_if(c, true, 1, T5);
    EM(0x9B008000u | (uint32_t)(T3 << 16 | T2 << 10 | T4 << 5 | T5)); /* remainder */
    if (sz == 4) { a_mov(A, 0, rax, T4); a_mov(A, 0, rdx, T5); }
    else if (sz == 2) { wr_gpr(c, &(x86_operand){ O_GPR, CPU_RAX, 2, 0 }, T4); wr_gpr(c, &(x86_operand){ O_GPR, CPU_RDX, 2, 0 }, T5); }
    else { wr_gpr(c, &(x86_operand){ O_GPR, CPU_RAX, 1, 0 }, T4); wr_gpr(c, &(x86_operand){ O_GPR, CPU_RAX, 1, 1 }, T5); }
}
/* stack */
static bool stack_ordered(comp *c, bool is_call) {
    cpu_tso_mode t = c->a->cfg.tso;
    if (!soft_order(c->a)) return false;
    if (t == CPU_TSO_STRICT) return true;
    return !(is_call || c->frame_private);
}
static void st_count(comp *c, bool ord) { c->st_mem++; c->st_elided += !ord; }
static void push_reg(comp *c, int r, bool is_call) {
    bool o = stack_ordered(c, is_call);
    st_count(c, o);
    if (o) { a_addsub_imm(A, 1, true, false, R_SP, R_SP, 8); EM(0xC89FFC00u | (uint32_t)(R_SP << 5 | r)); }
    else EM(0xF81F8C00u | (uint32_t)(R_SP << 5 | r));
}
static void pop_reg(comp *c, int r) {
    bool o = stack_ordered(c, false);
    st_count(c, o);
    if (o) { EM(0xC8DFFC00u | (uint32_t)(R_SP << 5 | r)); a_addsub_imm(A, 1, false, false, R_SP, R_SP, 8); }
    else EM(0xF8408400u | (uint32_t)(R_SP << 5 | r));
}

bool lower_int(comp *c, const x86_insn *in) {
    const x86_operand *d = &in->o[0], *s = &in->o[1];
    int sz = in->opsize, x = sz == 8, ea, r;
    switch (in->op) {
    case X_ADD: case X_SUB: case X_AND: case X_OR: case X_XOR:
        if (in->lock) return lower_locked(c, in);
        return lower_alu(c, in);
    case X_CMP: case X_TEST: return lower_alu(c, in);
    case X_ADC: case X_SBB:
        if (in->lock) return false;
        lower_adcsbb(c, in); return true;
    case X_INC: case X_DEC: {
        if (in->lock) return lower_locked(c, in);
        bool dec = in->op == X_DEC, keep = lv(c, FL_C), nz = lv(c, FL_Z | FL_S | FL_O);
        r = rmw_begin(c, in, T_D, &ea);
        if (sz >= 4) {
            int dr = ea >= 0 ? T2 : raw(d);
            if (nz && keep) a_cset(A, T3, c->fk == FK_SUB ? A_CC : A_CS);
            a_addsub_imm(A, x, dec, nz, dr, r, 1);
            if (nz) { c->fk = dec ? FK_SUB : FK_ADD; if (keep) ins_c(c, T3, 0); }
            set_pf(c, dr);
            if (ea >= 0) rmw_end(c, in, ea, dr);
        } else {
            int sh = 32 - 8 * sz;
            if (nz) {
                if (keep) a_cset(A, T3, c->fk == FK_SUB ? A_CC : A_CS);
                a_lsl_i(A, 0, T2, r, sh);
                a_movi32(A, T4, 1u << sh);
                a_rrr(A, dec ? I_SUBS : I_ADDS, 0, T2, T2, T4);
                c->fk = dec ? FK_SUB : FK_ADD;
                a_lsr_i(A, 0, T2, T2, sh);
                if (keep) ins_c(c, T3, 0);
            } else a_addsub_imm(A, 0, dec, false, T2, r, 1);
            set_pf(c, T2);
            rmw_end(c, in, ea, T2);
        }
        return true;
    }
    case X_NOT:
        if (in->lock) return lower_locked(c, in);
        r = rmw_begin(c, in, T_D, &ea);
        if (ea < 0 && sz >= 4) { a_rrr(A, I_ORN, x, raw(d), XZR, r); return true; }
        a_rrr(A, I_ORN, x, T2, XZR, r); rmw_end(c, in, ea, T2); return true;
    case X_NEG:
        if (in->lock) return false;
        r = rmw_begin(c, in, T_D, &ea);
        if (sz >= 4) {
            int dr = ea >= 0 ? T2 : raw(d);
            a_rrr(A, lv(c, FL_NZCV) ? I_SUBS : I_SUB, x, dr, XZR, r);
            if (lv(c, FL_NZCV)) c->fk = FK_SUB;
            set_pf(c, dr);
            if (ea >= 0) rmw_end(c, in, ea, dr);
        } else {
            int sh = 32 - 8 * sz;
            a_rrr_sh(A, I_SUBS, 0, T2, XZR, r, SH_LSL, sh); c->fk = FK_SUB;
            a_lsr_i(A, 0, T2, T2, sh); set_pf(c, T2); rmw_end(c, in, ea, T2);
        }
        return true;
    case X_MOV:
        if (d->kind == O_GPR) {
            if (s->kind == O_IMM) {
                uint64_t v = sz == 8 ? (uint64_t)in->imm : sz == 4 ? (uint32_t)in->imm : sz == 2 ? (uint16_t)in->imm : (uint8_t)in->imm;
                if (sz >= 4) a_movi(A, raw(d), v); else { a_movi32(A, T_S, (uint32_t)v); wr_gpr(c, d, T_S); }
            } else if (s->kind == O_MEM && sz >= 4) load_int(c, in, sz, raw(d));
            else { r = rd(c, in, s, T_S); wr_gpr(c, d, r); }
        } else {
            if (s->kind == O_IMM && in->imm == 0) r = XZR; else r = rd(c, in, s, T_S);
            store_int(c, in, sz, r);
        }
        return true;
    case X_MOVZX: case X_MOVSX: {
        int ss = s->size; bool sx = in->op == X_MOVSX;
        int dr = sz >= 4 ? raw(d) : T_D;
        if (s->kind == O_MEM && !sx) load_int(c, in, ss, dr);
        else {
            int src = raw(s), lsb = s->high8 ? 8 : 0;
            if (s->kind == O_MEM) { load_int(c, in, ss, T_S); src = T_S; lsb = 0; }
            if (sx) a_sbfx(A, x, dr, src, lsb, 8 * ss); else a_ubfx(A, 0, dr, src, lsb, 8 * ss);
        }
        if (sz == 2) wr_gpr(c, d, dr);
        return true;
    }
    case X_MOVSXD:
        r = rd(c, in, s, T_S);
        if (x) a_sbfx(A, 1, raw(d), r, 0, 32); else if (sz == 4) a_mov(A, 0, raw(d), r); else wr_gpr(c, d, r);
        return true;
    case X_LEA: {
        x86_insn t = *in; t.seg = 0;
        if (t.base != X86_NOREG && t.index == X86_NOREG && !t.addr32 && sz >= 4) {
            uint64_t u = t.disp < 0 ? (uint64_t)-t.disp : (uint64_t)t.disp;
            if (u == 0) a_mov(A, x, raw(d), H(t.base));
            else if (a_addsub_imm_ok(u)) a_addsub_imm(A, x, t.disp < 0, false, raw(d), H(t.base), (uint32_t)u);
            else { r = addr_ea(c, &t); a_mov(A, x, raw(d), r); }
            return true;
        }
        if (t.riprel && x) {
            uint64_t target = (uint64_t)t.disp;
            if (c->rip_base_ok) {
                int64_t off = (int64_t)(target - c->rip_base);
                uint64_t u = off < 0 ? (uint64_t)-off : (uint64_t)off;
                if (u == 0) { a_mov(A, 1, raw(d), T7); return true; }
                if (a_addsub_imm_ok(u)) { a_addsub_imm(A, 1, off < 0, false, raw(d), T7, (uint32_t)u); return true; }
            }
            a_movi(A, raw(d), target);
            return true;
        }
        if (t.base != X86_NOREG && t.index != X86_NOREG && t.disp == 0 && !t.addr32 && sz >= 4) {
            a_rrr_sh(A, I_ADD, x, raw(d), H(t.base), H(t.index), SH_LSL, t.scale); return true;
        }
        r = addr_ea(c, &t);
        if (sz >= 4) a_mov(A, x, raw(d), r); else wr_gpr(c, d, r);
        return true;
    }
    case X_XCHG:
        if (d->kind == O_MEM) return lower_locked(c, in); /* implicit LOCK */
        if (sz >= 4) { a_mov(A, x, T_S, raw(d)); a_mov(A, x, raw(d), raw(s)); a_mov(A, 1, raw(s), T_S); }
        else { int p = rd(c, in, d, T_D), q = rd(c, in, s, T_S); a_mov(A, 0, T2, p); a_mov(A, 0, T3, q); wr_gpr(c, d, T3); wr_gpr(c, s, T2); }
        return true;
    case X_XADD:
        if (in->lock) return lower_locked(c, in);
        r = rmw_begin(c, in, T_D, &ea);
        a_mov(A, 1, T5, r);                       /* old */
        { int q = rd(c, in, s, T_S);
          if (q != T_S) a_mov(A, 1, T_S, q);
          add_flags_only(c, false, sz, T5, T_S);
          a_rrr(A, I_ADD, x, T4, T5, T_S);
          wr_gpr(c, s, T5);                       /* source first: XADD r,r leaves the sum */
          rmw_end(c, in, ea, T4); }
        return true;
    case X_CMPXCHG: lower_cmpxchg(c, in); return true;
    case X_CMPXCHG16B: lower_cmpxchg16b(c, in); return true;
    case X_CMPXCHG8B: lower_cmpxchg8b(c, in); return true;
    case X_MUL: case X_IMUL: case X_IMUL2: return lower_mul(c, in);
    case X_DIV: case X_IDIV: lower_div(c, in); return true;
    case X_ROL: case X_ROR: case X_SHL: case X_SHR: case X_SAR: return lower_shift(c, in);
    case X_SHLD: case X_SHRD: return lower_shxd(c, in);
    case X_BT: case X_BTS: case X_BTR: case X_BTC: return lower_bt(c, in);
    case X_CMOV: {
        r = rd(c, in, s, T_S);
        if ((in->cc >> 1) == 5) { /* P/NP: select without touching NZCV */
            pf_to_reg(c, T2);                                  /* 1 = NP */
            a_rrr(A, I_SUB, 1, T2, XZR, T2);                   /* mask: all ones if NP */
            int dd = raw(d);
            if ((in->cc & 1) == 0) a_rrr(A, I_ORN, 1, T2, XZR, T2);
            a_rrr(A, I_EOR, 1, T3, r, dd); a_rrr(A, I_AND, 1, T3, T3, T2); a_rrr(A, I_EOR, 1, T3, T3, dd);
            if (sz >= 4) a_mov(A, x, dd, T3); else wr_gpr(c, d, T3);
            return true;
        }
        int cc = cond_of(c, in->cc);
        if (sz >= 4) a_csel(A, x, raw(d), r, raw(d), cc);
        else { a_csel(A, 0, T2, r, raw(d), cc); wr_gpr(c, d, T2); }
        return true;
    }
    case X_SETCC:
        if ((in->cc >> 1) == 5) { pf_to_reg(c, T2); if (!(in->cc & 1)) { uint32_t e; a_logimm(1, 0, &e); a_and_imm(A, 0, 0x52000000u, T2, T2, e); } }
        else a_cset(A, T2, cond_of(c, in->cc));
        wr(c, in, d, T2);
        return true;
    case X_BSF: case X_BSR: {
        if (sz == 2) return false;
        r = rd(c, in, s, T_S);
        if (in->op == X_BSF) { EM(A_RBIT(x, T2, r)); EM(A_CLZ(x, T2, T2)); }
        else { EM(A_CLZ(x, T2, r)); uint32_t e; a_logimm(x ? 63 : 31, 0, &e); a_and_imm(A, 0, 0x52000000u, T2, T2, e); }
        a_rrr(A, I_ANDS, x, XZR, r, r);
        c->fk = FK_LOGIC;
        a_csel(A, 1, raw(d), T2, raw(d), A_NE);
        set_pf(c, T2);
        return true;
    }
    case X_TZCNT: case X_LZCNT:
        if (sz == 2) {
            r = rdz(c, in, s, T_S);
            if (in->op == X_TZCNT) { a_movi32(A, T2, 0x10000); a_rrr(A, I_ORR, 0, T2, T2, r); EM(A_RBIT(0, T2, T2)); EM(A_CLZ(0, T2, T2)); }
            else { a_lsl_i(A, 0, T2, r, 16); a_movi32(A, T3, 0x8000); a_rrr(A, I_ORR, 0, T2, T2, T3); EM(A_CLZ(0, T2, T2)); }
        } else {
            r = rd(c, in, s, T_S);
            if (in->op == X_TZCNT) { EM(A_RBIT(x, T2, r)); EM(A_CLZ(x, T2, T2)); } else EM(A_CLZ(x, T2, r));
        }
        if (lv(c, FL_ALL)) {
            if (lv(c, FL_Z)) { a_addsub_imm(A, 0, true, true, XZR, T2, 0); a_cset(A, T3, A_EQ); }
            a_addsub_imm(A, 0, true, true, XZR, T2, (uint32_t)(8 * sz)); /* C=1 iff result>=width iff src==0 */
            if (lv(c, FL_Z)) a_rmif(A, T3, 62, 4);
            c->fk = FK_ADD;
        }
        set_pf(c, T2);
        if (sz >= 4) a_mov(A, 0, raw(d), T2); else wr_gpr(c, d, T2);
        return true;
    case X_POPCNT:
        r = rdz(c, in, s, T_S);
        if (sz == 4) { a_mov(A, 0, T_S, r); r = T_S; }
        EM(v_fmov_vx(VT0, r)); EM(0x0E205800u | (VT0 << 5) | VT0); EM(0x0E31B800u | (VT0 << 5) | VT0);
        EM(v_fmov_wv(T2, VT0));
        if (lv(c, FL_ALL)) { a_addsub_imm(A, 0, true, true, XZR, T2, 0); c->fk = FK_SUB; if (lv(c, FL_P)) { a_movi32(A, R_PF, 1); c->pf_bit = false; } }
        if (sz >= 4) a_mov(A, 0, raw(d), T2); else wr_gpr(c, d, T2);
        return true;
    case X_ANDN: {
        x = in->o[0].size == 8;
        r = rd(c, in, &in->o[2], T_S);
        a_rrr(A, lv(c, FL_NZCV) ? I_BICS : I_BIC, x, raw(d), r, raw(s));
        if (lv(c, FL_NZCV)) c->fk = FK_LOGIC;
        set_pf(c, raw(d));
        return true;
    }
    case X_BEXTR: {
        x = d->size == 8;
        int bits = x ? 64 : 32;
        r = rd(c, in, s, T_S);
        unsigned cr = in->o[2].reg;
        if (c->known >> cr & 1) {
            unsigned st = c->kval[cr] & 0xff, len = (c->kval[cr] >> 8) & 0xff;
            if ((int)st >= bits || !len) a_movi32(A, raw(d), 0);
            else { if ((int)(st + len) > bits) len = (unsigned)bits - st; a_ubfx(A, x, raw(d), r, (int)st, (int)len); }
            if (lv(c, FL_ALL)) { c->live |= FL_Z; tst_res(c, raw(d), d->size); }
            return true;
        }
        int ctl = H(cr);
        a_ubfx(A, 0, T2, ctl, 0, 8); a_ubfx(A, 0, T3, ctl, 8, 8);
        a_rrr(A, I_LSRV, x, T_D, r, T2);
        a_addsub_imm(A, 0, true, true, XZR, T2, (uint32_t)bits);
        a_csel(A, x, T_D, T_D, XZR, A_CC);
        a_movi(A, T4, ~0ull);
        a_rrr(A, I_LSLV, x, T4, T4, T3);
        a_addsub_imm(A, 0, true, true, XZR, T3, (uint32_t)bits);
        a_rrr(A, I_BIC, x, T4, T_D, T4);
        a_csel(A, x, raw(d), T4, T_D, A_CC);
        c->fk = FK_SUB;
        if (lv(c, FL_ALL)) tst_res(c, raw(d), d->size);
        return true;
    }
    case X_BZHI: {
        x = d->size == 8;
        int bits = x ? 64 : 32;
        r = rd(c, in, s, T_S);
        a_ubfx(A, 0, T2, H(in->o[2].reg), 0, 8);
        a_movi(A, T4, ~0ull); a_rrr(A, I_LSLV, x, T4, T4, T2);
        a_addsub_imm(A, 0, true, true, XZR, T2, (uint32_t)bits);      /* CS: idx>=bits */
        a_cset(A, T3, A_CS);
        a_rrr(A, I_BIC, x, T4, r, T4);
        a_csel(A, x, raw(d), T4, r, A_CC);
        c->fk = FK_SUB;
        if (lv(c, FL_ALL)) { tst_res(c, raw(d), d->size); if (lv(c, FL_C)) ins_c(c, T3, 0); }
        return true;
    }
    case X_BLSR: case X_BLSI: case X_BLSMSK: {
        x = d->size == 8;
        r = rd(c, in, s, T_S);
        if (r != T_S) { a_mov(A, 1, T_S, r); r = T_S; }
        if (in->op == X_BLSI) a_rrr(A, I_SUB, x, T2, XZR, r); else a_addsub_imm(A, x, true, false, T2, r, 1);
        a_rrr(A, in->op == X_BLSMSK ? I_EOR : I_AND, x, raw(d), r, T2);
        if (lv(c, FL_ALL)) {
            if (lv(c, FL_C)) { a_rrr(A, I_ANDS, x, XZR, r, r); a_cset(A, T3, in->op == X_BLSI ? A_NE : A_EQ); }
            tst_res(c, raw(d), d->size);
            if (lv(c, FL_C)) ins_c(c, T3, 0);
        }
        return true;
    }
    case X_SHLX: case X_SHRX: case X_SARX:
        x = d->size == 8;
        r = rd(c, in, s, T_S);
        a_rrr(A, in->op == X_SHLX ? I_LSLV : in->op == X_SHRX ? I_LSRV : I_ASRV, x, raw(d), r, H(in->o[2].reg));
        return true;
    case X_RORX: x = d->size == 8; r = rd(c, in, s, T_S); a_extr(A, x, raw(d), r, r, (int)in->imm & (x ? 63 : 31)); return true;
    case X_MULX: {
        x = d->size == 8;
        r = rd(c, in, &in->o[2], T_S);
        int rdx = H(CPU_RDX);
        if (x) { EM(0x9BC07C00u | (uint32_t)(r << 16 | rdx << 5 | T3)); a_madd(A, 1, T2, rdx, r, XZR); }
        else { EM(0x9BA07C00u | (uint32_t)(r << 16 | rdx << 5 | T2)); a_lsr_i(A, 1, T3, T2, 32); }
        a_mov(A, x, raw(s), T2); a_mov(A, x, raw(d), T3);
        return true;
    }
    case X_BSWAP:
        if (sz == 2) return false;
        EM((x ? 0xDAC00C00u : 0x5AC00800u) | (uint32_t)(raw(d) << 5 | raw(d)));
        return true;
    case X_MOVBE:
        r = rd(c, in, s, T_S);
        EM((x ? 0xDAC00C00u : sz == 4 ? 0x5AC00800u : 0x5AC00400u) | (uint32_t)(r << 5 | T2));
        wr(c, in, d, T2);
        return true;
    case X_CRC32: {
        r = rd(c, in, s, T_S);
        int ss = s->size;
        EM(0x1AC05000u | (ss == 8 ? 0x80000000u : 0) | (uint32_t)lg(ss) << 10 | (uint32_t)(r << 16 | raw(d) << 5 | raw(d)));
        return true;
    }
    case X_CBW:
        if (sz == 8) a_sbfx(A, 1, H(0), H(0), 0, 32);
        else if (sz == 4) a_sbfx(A, 0, H(0), H(0), 0, 16);
        else { a_sbfx(A, 0, T2, H(0), 0, 8); wr_gpr(c, &(x86_operand){ O_GPR, 0, 2, 0 }, T2); }
        return true;
    case X_CWD:
        if (sz == 8) a_asr_i(A, 1, H(CPU_RDX), H(0), 63);
        else if (sz == 4) a_asr_i(A, 0, H(CPU_RDX), H(0), 31);
        else { a_sbfx(A, 0, T2, H(0), 15, 1); wr_gpr(c, &(x86_operand){ O_GPR, CPU_RDX, 2, 0 }, T2); }
        return true;
    case X_PUSH:
        if (sz != 8) return false;
        if (d->kind == O_IMM) { a_movi(A, T_S, (uint64_t)in->imm); r = T_S; }
        else r = rd(c, in, d, T_S);
        if (r == R_SP) { a_mov(A, 1, T_S, R_SP); r = T_S; }
        push_reg(c, r, false);
        return true;
    case X_POP:
        if (sz != 8) return false;
        if (d->kind == O_GPR && d->reg != CPU_RSP) pop_reg(c, raw(d));
        else if (d->kind == O_GPR) { pop_reg(c, T_S); a_mov(A, 1, R_SP, T_S); }
        else { pop_reg(c, T_D); store_int(c, in, 8, T_D); } /* EA uses RSP after increment, per SDM */
        return true;
    case X_LEAVE: a_mov(A, 1, R_SP, H(CPU_RBP)); pop_reg(c, H(CPU_RBP)); return true;
    case X_PUSHF: call_spill(c, h_pushf, 0); return true;
    case X_POPF: call_spill(c, h_popf, 0); c->fk = FK_SUB; c->pf_bit = false; return true;
    case X_NOP: case X_PREFETCH: case X_CLD: return true;   /* architecturally effect-free hints; DF is never set (STD is rejected) */
    case X_PAUSE: EM(0xD503203Fu); return true;
    case X_STC: case X_CLC:
        if (lv(c, FL_C)) { a_movi32(A, T4, in->op == X_STC); ins_c(c, T4, 0); }
        return true;
    case X_CMC:
        if (c->fk == FK_LOGIC) c->fk = FK_ADD;
        if (c->fk == FK_ADD) c->fk = FK_SUB; else c->fk = FK_ADD;
        return true;
    case X_MFENCE: EM(A_DMB_ISH); return true;
    case X_LFENCE: EM(A_DMB_ISHLD); return true;
    case X_SFENCE: case X_CLFLUSH: EM(A_DMB_ISHST); return true;
    case X_CLZERO: {
        a_movi(A, T2, ~63ull);
        a_rrr(A, I_AND, 1, T_EA, H(CPU_RAX), T2);
        for (int off = 0; off < 64; off += 8) {
            amode m = { T_EA, off, -1, 0 };
            if (mem_ordered(c)) ordered_ldst(c, m, 8, false, 31);
            else ldst_mode(c, m, 8, false, 31);
        }
        return true;
    }
    case X_CPUID: hw_fence(c); call_spill(c, h_cpuid, 0); return true;   /* CPUID serializes: no later load passes an earlier store */
    case X_RDTSC:
    case X_RDTSCP:
        if (c->a->rdtsc_mode) {
            EM(A_ISB);                                         /* serialize prior ops & prevent speculative backwards reads */
            EM(0xD53BE040u | (uint32_t)T_S);                   /* mrs x10, cntvct_el0 */
            if (c->a->rdtsc_mode == 1) {                       /* 1 GHz: t*3 + (t>>2)*2 + (t>>4) */
                a_rrr_sh(A, I_ADD, 1, T2, T_S, T_S, SH_LSL, 1);
                a_lsr_i(A, 1, T3, T_S, 2);
                a_rrr_sh(A, I_ADD, 1, T2, T2, T3, SH_LSL, 1);
                a_rrr_sh(A, I_ADD, 1, T2, T2, T_S, SH_LSR, 4);
            } else {                                           /* 24 MHz: (148 + 7/16) * cntvct = 3.5625 GHz */
                a_movi32(A, T_D, 148);
                a_madd(A, 1, T2, T_S, T_D, XZR);
                a_movi32(A, T_D, 7);
                a_madd(A, 1, T3, T_S, T_D, XZR);
                a_rrr_sh(A, I_ADD, 1, T2, T2, T3, SH_LSR, 4);
            }
            a_mov(A, 0, H(CPU_RAX), T2);
            a_lsr_i(A, 1, H(CPU_RDX), T2, 32);
            if (in->op == X_RDTSCP) a_movi32(A, H(CPU_RCX), 0);
            return true;
        }
        call_spill(c, h_rdtsc, in->op == X_RDTSCP ? 1 : 0);
        return true;
    case X_XGETBV: call_spill(c, h_xgetbv, 0); return true;
    case X_LDMXCSR: case X_STMXCSR:
        r = addr_ea(c, in); a_ldst(A, 8, false, r, R_CTX, CTX(ea), T_EA2);
        call_spill(c, in->op == X_LDMXCSR ? h_ldmxcsr : h_stmxcsr, 0); return true;
    case X_MOVS: case X_STOS:
        if (in->rep == 0xF2 || in->seg) return false;
        call_spill(c, h_string, (uint64_t)sz | (in->rep ? 0x100 : 0) | (in->op == X_MOVS ? 0x200 : 0)); return true;
    default: return false;
    }
}

/* Emission helpers for control flow live in aot_region.c; stack primitives are shared through these. */
void emit_push(comp *c, int r, bool is_call);
void emit_pop(comp *c, int r);
void emit_push(comp *c, int r, bool is_call) { push_reg(c, r, is_call); }
void emit_pop(comp *c, int r) { pop_reg(c, r); }
int emit_rd64(comp *c, const x86_insn *in, int tmp);
int emit_rd64(comp *c, const x86_insn *in, int tmp) { return rd(c, in, &in->o[0], tmp); }
