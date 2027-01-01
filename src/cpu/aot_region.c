/* Region discovery, liveness, TSO escape analysis and control-flow emission. */
#include "aot_int.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <libkern/OSCacheControl.h>
#define A (&c->as)
void emit_push(comp *c, int r, bool is_call);
void emit_pop(comp *c, int r);
int emit_rd64(comp *c, const x86_insn *in, int tmp);

bool comp_grow(void **p, uint32_t *cap, uint32_t need, size_t esz) {
    if (need <= *cap) return true;
    uint32_t n = *cap ? *cap * 2 : 256;
    while (n < need) n *= 2;
    void *q = realloc(*p, (size_t)n * esz);
    if (!q) return false;
    *p = q; *cap = n;
    return true;
}

/* liveness facts */
static uint8_t cc_use(unsigned cc) {
    static const uint8_t u[8] = { FL_O, FL_C, FL_Z, FL_C | FL_Z, FL_S, FL_P, FL_S | FL_O, FL_S | FL_O | FL_Z };
    return u[(cc >> 1) & 7];
}
void op_flags(const x86_insn *in, bool no_abi, uint8_t *use, uint8_t *def) {
    *use = 0; *def = 0;
    switch (in->op) {
    case X_ADD: case X_SUB: case X_CMP: case X_AND: case X_OR: case X_XOR: case X_TEST: case X_NEG: case X_XADD: case X_CMPXCHG:
    case X_MUL: case X_IMUL: case X_IMUL2: case X_DIV: case X_IDIV: case X_BSF: case X_BSR: case X_TZCNT: case X_LZCNT: case X_POPCNT:
    case X_ANDN: case X_BEXTR: case X_BZHI: case X_BLSR: case X_BLSI: case X_BLSMSK: case X_UCOMISS: case X_UCOMISD: case X_COMISS: case X_COMISD:
    case X_PTEST: case X_VTESTPS: case X_VTESTPD: case X_PCMPESTRI: case X_PCMPESTRM: case X_PCMPISTRI: case X_PCMPISTRM: case X_POPF:
        *def = FL_ALL; break;
    case X_ADC: case X_SBB: *use = FL_C; *def = FL_ALL; break;
    case X_INC: case X_DEC: *def = FL_ALL & ~FL_C; break;
    case X_SHL: case X_SHR: case X_SAR: case X_SHLD: case X_SHRD: {
        const x86_operand *cnt = &in->o[in->op == X_SHLD || in->op == X_SHRD ? 2 : 1];
        if (cnt->kind == O_IMM && (in->imm & (in->opsize == 8 ? 63 : 31))) *def = FL_ALL;
        break;
    }
    case X_ROL: case X_ROR: if (in->o[1].kind == O_IMM && (in->imm & (in->opsize == 8 ? 63 : 31))) *def = FL_C | ((in->imm & 63) == 1 ? FL_O : 0); break;
    case X_BT: case X_BTS: case X_BTR: case X_BTC: case X_STC: case X_CLC: *def = FL_C; break;
    case X_CMC: *use = *def = FL_C; break;
    case X_CMPXCHG16B: case X_CMPXCHG8B: *def = FL_Z; break;
    case X_CMOV: case X_SETCC: case X_JCC: *use = cc_use(in->cc); break;
    case X_PUSHF: *use = FL_ALL; break;
    case X_CALL: case X_CALLI: case X_RET: if (no_abi) *use = FL_ALL; else *def = FL_ALL; break;
    case X_JMPI: case X_INT: case X_INT3: case X_UD2: case X_INVALID: *use = FL_ALL; break;
    default: break;
    }
}
static void op_hi(const x86_insn *in, bool no_abi, uint16_t *use, uint16_t *def) {
    *use = *def = 0;
    switch (in->op) {
    case X_CALL: case X_CALLI: *use = no_abi ? 0xffff : 0x003f; *def = no_abi ? 0 : 0xffff; return;
    case X_RET: *use = no_abi ? 0xffff : 0x000f; return;
    case X_JMPI: case X_INT: case X_INT3: case X_UD2: case X_INVALID: *use = 0xffff; return;
    case X_VZEROUPPER: case X_VZEROALL: *def = 0xffff; return;
    case X_PCMPESTRM: case X_PCMPISTRM: if (in->vex) *def = 1; return;
    default: break;
    }
    if (!in->vex) return;
    bool zi = (in->op == X_XORPS || in->op == X_PXOR || in->op == X_XORPD) && in->o[2].kind == O_VEC && in->o[1].reg == in->o[2].reg;
    for (int i = 0; i < in->nops; i++) {
        const x86_operand *o = &in->o[i];
        if (o->kind != O_VEC) continue;
        uint16_t b = (uint16_t)(1u << o->reg);
        if (i == 0) {
            if (in->op == X_FMA && o->size == 32) *use |= b;
            else if (in->op == X_VTESTPS || in->op == X_VTESTPD || in->op == X_PTEST) { if (o->size == 32) *use |= b; }
            else if (in->op == X_UCOMISS || in->op == X_UCOMISD || in->op == X_COMISS || in->op == X_COMISD || in->op == X_PCMPESTRI || in->op == X_PCMPISTRI) {}
            else *def |= b;
        } else if (o->size == 32 && !zi) *use |= b;
    }
}

/* decode / explore */
static uint32_t rhash(uint64_t r, uint32_t cap) { return (uint32_t)((r * 0x9E3779B97F4A7C15ull) >> 40) & (cap - 1); }
static int32_t rfind(comp *c, uint64_t rip) {
    for (uint32_t h = rhash(rip, c->rmap_cap);; h = (h + 1) & (c->rmap_cap - 1)) {
        uint32_t v = c->rmap[h];
        if (!v) return -1;
        if (c->in[v - 1].rip == rip) return (int32_t)(v - 1);
    }
}
static void rput(comp *c, uint64_t rip, uint32_t idx) {
    uint32_t h = rhash(rip, c->rmap_cap);
    while (c->rmap[h]) h = (h + 1) & (c->rmap_cap - 1);
    c->rmap[h] = idx + 1;
}
static cpu_status mk_err(comp *c, cpu_status st, uint64_t rip, const uint8_t *p, size_t n, const char *what) {
    cpu_error *e = c->err;
    memset(e, 0, sizeof *e);
    e->status = st; e->rip = rip; e->nbytes = (uint8_t)(n > 15 ? 15 : n);
    memcpy(e->bytes, p, e->nbytes);
    char hex[48] = "";
    for (unsigned i = 0; i < e->nbytes; i++) snprintf(hex + 3 * i, 4, "%02x ", e->bytes[i]);
    snprintf(e->msg, sizeof e->msg, "%s at guest RIP 0x%llx: %s", what, (unsigned long long)rip, hex);
    return st;
}
static bool is_term(unsigned op) {
    return op == X_JMP || op == X_JMPI || op == X_RET || op == X_INT3 || op == X_INT || op == X_UD2 || op == X_INVALID || op == X_CALL || op == X_CALLI ||
           op == X_JCC || op == X_JRCXZ;
}
static bool in_fn(comp *c, uint64_t t) { return t >= c->fn_lo && t < c->fn_hi; }
/* The row {begin, end, unwind} of .pdata that holds rip; NULL: none (a leaf function, or code without a table). */
static const uint32_t *fn_row(const code_range *cr, uint64_t rip) {
    if (!cr || !cr->pdata) return NULL;
    size_t lo = 0, hi = cr->npdata;
    uint64_t rva = rip - cr->image_base;
    while (lo < hi) { size_t m = (lo + hi) / 2; if (cr->pdata[3 * m] <= rva) lo = m + 1; else hi = m; }
    return lo && rva < cr->pdata[3 * (lo - 1) + 1] ? &cr->pdata[3 * (lo - 1)] : NULL;
}
/* Can t be the target of a tail call, where the ABI leaves no flag and no upper half of ymm6-15 alive? Not inside a row, and not at the start
 * of a row chained to another one: that is a further piece of the same function, whose first instructions may read what the piece before set. */
static bool fn_entry(const comp *c, uint64_t t) {
    const code_range *cr = range_of(c->a, t);
    const uint32_t *r = fn_row(cr, t);
    if (!r) return true;
    if (t != cr->image_base + r[0] || (r[2] & 1)) return false; /* odd: the unwind data of another row */
    return !r[2] || !((*(const uint8_t *)(uintptr_t)(cr->image_base + r[2])) >> 3 & 4);
}
static cpu_status explore(comp *c, uint64_t entry) {
    const code_range *cr = range_of(c->a, entry);
    if (!cr) return mk_err(c, CPU_ERR_BAD_RIP, entry, NULL, 0, "control transfer outside registered code");
    c->fn_lo = cr->lo; c->fn_hi = cr->hi; c->fn_known = false;
    uint32_t unw = 0;
    const uint32_t *row = fn_row(cr, entry);
    if (row) {
        c->fn_lo = cr->image_base + row[0]; c->fn_hi = cr->image_base + row[1]; c->fn_known = true;
        if (c->fn_hi > cr->hi) c->fn_hi = cr->hi;
        unw = row[2];
    }
    c->frame_private = c->a->cfg.tso == CPU_TSO_ELIDED && entry == c->fn_lo;
    if ((unw & 1) || (unw && (*(const uint8_t *)(uintptr_t)(cr->image_base + unw) >> 3))) c->frame_private = false; /* EH/unwind handler or chained */
    const uint32_t max = 4096;
    if (!c->rmap_cap) { c->rmap_cap = 1u << 16; c->rmap = malloc(c->rmap_cap * 4); if (!c->rmap) return CPU_ERR_NOMEM; memset(c->rmap, 0, c->rmap_cap * 4); }
    else { for (uint32_t i = 0; i < c->nin; i++) { uint32_t h = rhash(c->in[i].rip, c->rmap_cap); while (c->rmap[h]) { c->rmap[h] = 0; h = (h + 1) & (c->rmap_cap - 1); } } }
    c->nin = 0; c->nwork = 0;
    if (!comp_grow((void **)&c->work, &c->work_cap, 1, 8)) return CPU_ERR_NOMEM;
    c->work[c->nwork++] = entry;
    while (c->nwork) {
        uint64_t rip = c->work[--c->nwork];
        if (rip != entry && ht_find(c->a, rip)) { c->frame_private = false; continue; } /* already translated: becomes an exit */
        while (in_fn(c, rip) && c->nin < max) {
            if (c->nin && rfind(c, rip) >= 0) break;
            if (!comp_grow((void **)&c->in, &c->cap, c->nin + 1, sizeof *c->in)) return CPU_ERR_NOMEM;
            x86_insn *in = &c->in[c->nin];
            const uint8_t *p = (const uint8_t *)(uintptr_t)rip;
            size_t avail = (size_t)(c->fn_hi - rip);
            int s = x86_decode(p, avail, rip, in);
            if (s != DEC_OK) {
                /* an instruction cut by the function bound may still be whole in the range */
                if (s == DEC_TRUNCATED && cr->hi > c->fn_hi) s = x86_decode(p, (size_t)(cr->hi - rip), rip, in);
            }
            if (s != DEC_OK) {
                size_t n = (size_t)(cr->hi - rip);
                cpu_status st = s == DEC_TRUNCATED ? CPU_ERR_TRUNCATED : s == DEC_BADLOCK ? CPU_ERR_BAD_LOCK : CPU_ERR_UNKNOWN_OP;
                mk_err(c, st, rip, p, n, s == DEC_TRUNCATED ? "truncated instruction" : s == DEC_BADLOCK ? "invalid LOCK prefix" : "unknown opcode");
                if (!c->a->cfg.lazy_unknown) return st;
                in->op = X_INVALID; in->imm = st; in->len = 1; in->rip = rip;
            }
            rput(c, rip, c->nin++);
            in = &c->in[c->nin - 1];
            uint64_t next = rip + in->len;
            if (is_term(in->op)) {
                if (!comp_grow((void **)&c->work, &c->work_cap, c->nwork + 2, 8)) return CPU_ERR_NOMEM;
                bool follow = in->op == X_CALL || in->op == X_CALLI || in->op == X_JCC || in->op == X_JRCXZ;
                if (follow && in_fn(c, next)) c->work[c->nwork++] = next;
                if ((in->op == X_JMP || in->op == X_JCC || in->op == X_JRCXZ) && in_fn(c, (uint64_t)in->imm)) c->work[c->nwork++] = (uint64_t)in->imm;
                break;
            }
            if (ht_find(c->a, next)) { c->frame_private = false; break; }
            rip = next;
        }
        if (c->nin >= max) c->frame_private = false;
    }
    return CPU_OK;
}
static comp *g_sort; /* compile lock held */
static int cmp_rip(const void *a, const void *b) {
    uint64_t x = g_sort->in[*(const uint32_t *)a].rip, y = g_sort->in[*(const uint32_t *)b].rip;
    return x < y ? -1 : x > y;
}
static cpu_status build_blocks(comp *c, uint64_t entry) {
    uint32_t n = c->nin;
    uint32_t *o = realloc(c->order, (n + 1) * 4); if (!o) return CPU_ERR_NOMEM; c->order = o;
    uint8_t *e = realloc(c->elide, n + 1); if (!e) return CPU_ERR_NOMEM; c->elide = e;
    uint8_t *f = realloc(c->fl_after, n + 1); if (!f) return CPU_ERR_NOMEM; c->fl_after = f;
    uint16_t *h = realloc(c->hi_after, 2 * (n + 1)); if (!h) return CPU_ERR_NOMEM; c->hi_after = h;
    for (uint32_t i = 0; i < n; i++) o[i] = i;
    g_sort = c;
    bool sorted = true;
    for (uint32_t i = 1; i < n; i++) if (c->in[i].rip < c->in[i - 1].rip) { sorted = false; break; }
    if (!sorted) qsort(o, n, 4, cmp_rip);
    memset(e, 0, n); /* temporarily: leader marks */
    for (uint32_t i = 0; i < n; i++) {
        const x86_insn *in = &c->in[i];
        int32_t k;
        if (in->rip == entry) e[i] = 1;
        if (is_term(in->op)) {
            if ((k = rfind(c, in->rip + in->len)) >= 0) e[k] = 1;
            if ((in->op == X_JMP || in->op == X_JCC || in->op == X_JRCXZ) && (k = rfind(c, (uint64_t)in->imm)) >= 0) e[k] = 1;
        }
    }
    c->nb = 0;
    for (uint32_t i = 0; i < n;) {
        if (!comp_grow((void **)&c->b, &c->bcap, c->nb + 1, sizeof *c->b)) return CPU_ERR_NOMEM;
        block *b = &c->b[c->nb++];
        memset(b, 0, sizeof *b);
        b->first = i; b->rip = c->in[o[i]].rip;
        for (;;) {
            const x86_insn *in = &c->in[o[i]];
            b->n++; i++;
            b->end = in->rip + in->len;
            if (is_term(in->op)) {
                switch (in->op) {
                case X_JMP: b->succ[b->nsucc++] = (uint64_t)in->imm; break;
                case X_JCC: case X_JRCXZ: b->succ[b->nsucc++] = b->end; b->succ[b->nsucc++] = (uint64_t)in->imm; break;
                case X_CALL: case X_CALLI: b->succ[b->nsucc++] = b->end; break;
                default: break;
                }
                break;
            }
            if (i >= n || e[o[i]] || c->in[o[i]].rip != b->end) { b->succ[b->nsucc++] = b->end; break; }
        }
    }
    for (uint32_t i = 0; i < c->nb; i++)
        for (int k = 0; k < c->b[i].nsucc; k++) {
            int32_t f2 = -1; uint32_t lo = 0, hi = c->nb;
            while (lo < hi) { uint32_t m = (lo + hi) / 2; if (c->b[m].rip < c->b[i].succ[k]) lo = m + 1; else hi = m; }
            if (lo < c->nb && c->b[lo].rip == c->b[i].succ[k]) f2 = (int32_t)lo;
            c->b[i].si[k] = f2;
        }
    memset(e, 0, n);
    return CPU_OK;
}
static bool leaves_fn(comp *c, uint64_t t) { return c->fn_known && !c->a->cfg.no_abi && !in_fn(c, t); }
static uint32_t piece_exits(comp *c) {
    uint32_t n = 0;
    for (uint32_t i = 0; i < c->nb; i++)
        for (int k = 0; k < c->b[i].nsucc; k++) {
            uint64_t t = c->b[i].succ[k];
            n += c->b[i].si[k] < 0 && leaves_fn(c, t) && !ht_find(c->a, t) && !fn_entry(c, t);
        }
    return n;
}
static void ext_live(comp *c, uint64_t t, uint8_t *fl, uint16_t *hi) {
    blk_ent *e = ht_find(c->a, t);
    if (e) { *fl = e->fl_live; *hi = e->hi_live; }
    else if (leaves_fn(c, t) && (c->a->piece_tail || fn_entry(c, t))) { *fl = 0; *hi = 0x003f; } /* tail call */
    else { *fl = FL_ALL; *hi = 0xffff; }
}
static void liveness(comp *c) {
    bool na = c->a->cfg.no_abi, ch = true;
    while (ch) {
        ch = false;
        for (uint32_t bi = c->nb; bi-- > 0;) {
            block *b = &c->b[bi];
            uint8_t fl = 0; uint16_t hi = 0;
            for (int k = 0; k < b->nsucc; k++) {
                uint8_t f; uint16_t h;
                if (b->si[k] >= 0) { f = c->b[b->si[k]].fl_in; h = c->b[b->si[k]].hi_in; } else ext_live(c, b->succ[k], &f, &h);
                fl |= f; hi |= h;
            }
            b->fl_out = fl; b->hi_out = hi;
            for (uint32_t i = b->n; i-- > 0;) {
                uint32_t ix = c->order[b->first + i];
                const x86_insn *in = &c->in[ix];
                uint8_t u, d; uint16_t hu, hd;
                op_flags(in, na, &u, &d); op_hi(in, na, &hu, &hd);
                c->fl_after[ix] = fl; c->hi_after[ix] = hi;
                fl = (uint8_t)((fl & ~d) | u); hi = (uint16_t)((hi & ~hd) | hu);
            }
            if (fl != b->fl_in || hi != b->hi_in) { b->fl_in = fl; b->hi_in = hi; ch = true; }
        }
    }
}

/* escape analysis */
typedef struct { bool seen, rsp_ok, rbp_ok; int64_t rsp, rsp_hi, rbp; } fstate;
static bool mem_real(const x86_insn *in) { return in->has_mem && in->op != X_LEA && in->op != X_NOP && in->op != X_PREFETCH; }
static bool mem_load_only(const x86_insn *in) {
    return !in->lock && (in->o[0].kind != O_MEM || in->op == X_CMP || in->op == X_TEST || in->op == X_PUSH || in->op == X_CALLI || in->op == X_JMPI || in->op == X_BT);
}
static int mem_size(const x86_insn *in) {
    for (int i = 0; i < in->nops; i++) if (in->o[i].kind == O_MEM) return in->o[i].size ? in->o[i].size : 16;
    return 16;
}
/* Transfer one instruction. Returns false if a frame address may escape. */
static bool frame_step(fstate *s, const x86_insn *in) {
    bool rbp_fp = s->rbp_ok;
    if (in->has_mem && (in->index == CPU_RSP || (rbp_fp && in->index == CPU_RBP))) return false;
    if (in->has_mem && in->op == X_LEA && (in->base == CPU_RSP || (rbp_fp && in->base == CPU_RBP))) {
        int64_t b = in->base == CPU_RSP ? s->rsp : s->rbp;
        bool ok = in->base == CPU_RSP ? s->rsp_ok : s->rbp_ok;
        if (in->index != X86_NOREG || in->opsize != 8) return false;
        if (in->o[0].reg == CPU_RSP) {
            if (in->base == CPU_RSP && !s->rsp_ok) { s->rsp_hi += in->disp; return s->rsp_hi <= 0; }
            s->rsp = s->rsp_hi = b + in->disp; s->rsp_ok = ok; return true;
        }
        if (in->o[0].reg == CPU_RBP) { s->rbp = b + in->disp; s->rbp_ok = ok; return ok; }
        return false;
    }
    switch (in->op) {
    case X_PUSH:
        if (in->o[0].kind == O_GPR && (in->o[0].reg == CPU_RSP || (rbp_fp && in->o[0].reg == CPU_RBP))) return false;
        s->rsp -= 8; s->rsp_hi -= 8; return true;
    case X_POP:
        s->rsp += 8; s->rsp_hi += 8;
        if (!s->rsp_ok && s->rsp_hi > 0) return false;
        if (in->o[0].kind == O_GPR) { if (in->o[0].reg == CPU_RSP) return false; if (in->o[0].reg == CPU_RBP) s->rbp_ok = false; }
        return true;
    case X_PUSHF: s->rsp -= 8; s->rsp_hi -= 8; return true;
    case X_POPF: s->rsp += 8; s->rsp_hi += 8; return s->rsp_ok || s->rsp_hi <= 0;
    case X_LEAVE: if (!s->rbp_ok) return false; s->rsp = s->rsp_hi = s->rbp + 8; s->rsp_ok = true; s->rbp_ok = false; return true;
    case X_ADD: case X_SUB:
        if (in->o[0].kind == O_GPR && in->o[0].reg == CPU_RSP && in->opsize == 8 && in->o[1].kind == O_IMM) {
            int64_t d = in->op == X_ADD ? in->imm : -in->imm;
            s->rsp += d; s->rsp_hi += d; return s->rsp_ok || s->rsp_hi <= 0;
        }
        break;
    case X_AND:
        if (in->o[0].kind == O_GPR && in->o[0].reg == CPU_RSP && in->o[1].kind == O_IMM && in->opsize == 8) {
            uint64_t m = (uint64_t)in->imm, inv = ~m + 1;
            if ((int64_t)m < 0 && inv && inv <= 4096 && (inv & (inv - 1)) == 0) { s->rsp_ok = false; return true; }
            return false;
        }
        break;
    case X_XOR:
        if (rbp_fp && in->opsize >= 4 && in->o[0].kind == O_GPR && in->o[1].kind == O_GPR && in->o[0].reg == CPU_RBP && in->o[1].reg == CPU_RBP) {
            s->rbp_ok = false; return true;
        }
        break;
    case X_MOV:
        if (in->o[0].kind == O_GPR && in->o[1].kind == O_GPR && in->opsize == 8) {
            if (in->o[0].reg == CPU_RBP && in->o[1].reg == CPU_RSP) { s->rbp = s->rsp; s->rbp_ok = s->rsp_ok; return s->rsp_ok; }
            if (in->o[0].reg == CPU_RSP && in->o[1].reg == CPU_RBP && rbp_fp) { s->rsp = s->rsp_hi = s->rbp; s->rsp_ok = true; return true; }
        }
        break;
    default: break;
    }
    for (int i = 0; i < in->nops; i++) {
        if (in->o[i].kind != O_GPR || in->o[i].high8) continue;
        if (in->o[i].reg == CPU_RSP) return false;
        if (in->o[i].reg == CPU_RBP && rbp_fp) {
            bool pure_def = i == 0 && (in->op == X_MOV || in->op == X_LEA || in->op == X_MOVZX || in->op == X_MOVSX || in->op == X_MOVSXD) && in->o[0].size >= 4;
            if (pure_def && !(in->nops > 1 && in->o[1].kind == O_GPR && in->o[1].reg == CPU_RBP)) s->rbp_ok = false;
            else return false;
        }
    }
    return true;
}
static bool frame_elig(const fstate *s, const x86_insn *in) {
    if (!in->has_mem || in->index != X86_NOREG || in->seg || in->addr32 || in->riprel) return false;
    int sz = mem_size(in);
    if (s->rsp_ok) {
        int64_t a;
        if (in->base == CPU_RSP) a = s->rsp + in->disp;
        else if (in->base == CPU_RBP && s->rbp_ok) a = s->rbp + in->disp;
        else return false;
        return a >= s->rsp && a + sz <= 0;
    }
    if (in->base == CPU_RSP) return in->disp >= 0 && s->rsp_hi + in->disp + sz <= 0;
    if (in->base == CPU_RBP && s->rbp_ok) { int64_t a = s->rbp + in->disp; return a >= s->rsp_hi && a + sz <= 0; }
    return false;
}
static cpu_status escape_pass(comp *c, uint64_t entry) {
    if (c->a->cfg.tso != CPU_TSO_ELIDED) return CPU_OK;
    uint32_t n = c->nb;
    fstate *st = calloc(n ? n : 1, sizeof *st);
    uint32_t *wl = malloc((n + 1) * 2 * 4);
    if (!st || !wl) { free(st); free(wl); return CPU_ERR_NOMEM; }
    bool priv = c->frame_private;
    if (priv) {
        uint32_t head = 0, tail = 0, cap = (n + 1) * 2;
        for (uint32_t i = 0; i < n; i++) if (c->b[i].rip == entry) { st[i] = (fstate){ true, true, false, 0, 0, 0 }; wl[tail++] = i; }
        while (head != tail && priv) {
            uint32_t bi = wl[head]; head = (head + 1) % cap;
            block *b = &c->b[bi];
            fstate s = st[bi];
            for (uint32_t k = 0; k < b->n && priv; k++) {
                uint32_t ix = c->order[b->first + k];
                const x86_insn *in = &c->in[ix];
                if (in->op == X_JMPI && !(s.rsp_ok && s.rsp == 0)) { priv = false; break; }
                if (in->op == X_INVALID) { priv = false; break; }
                if (mem_real(in) && frame_elig(&s, in)) c->elide[ix] |= 1; else c->elide[ix] |= 2;
                if (!frame_step(&s, in)) priv = false;
            }
            for (int k = 0; k < b->nsucc && priv; k++) {
                int32_t t = b->si[k];
                if (t < 0) { if (!(s.rsp_ok && s.rsp == 0)) priv = false; continue; }
                fstate *d = &st[t];
                if (!d->seen) { *d = s; d->seen = true; wl[tail] = (uint32_t)t; tail = (tail + 1) % cap; if (tail == head) priv = false; }
                else {
                    if (d->rbp_ok != s.rbp_ok || (d->rbp_ok && d->rbp != s.rbp)) priv = false;
                    if (d->rsp_ok != s.rsp_ok || (d->rsp_ok ? d->rsp != s.rsp : d->rsp_hi != s.rsp_hi)) priv = false; /* disagreeing depth: give up */
                }
            }
        }
    }
    c->frame_private = priv;
    free(st); free(wl);
    for (uint32_t i = 0; i < c->nin; i++) {
        const x86_insn *in = &c->in[i];
        bool e = priv && c->elide[i] == 1;
        if (mem_real(in) && mem_load_only(in)) {
            if (in->seg == 5 && in->base == X86_NOREG && in->index == X86_NOREG && !in->riprel && in->disp >= 0 && in->disp + mem_size(in) <= 0x2000) e = true;
            if (in->riprel && !in->seg)
                if (ro_contains(c->a, (uint64_t)in->disp, (uint64_t)mem_size(in))) e = true;
        }
        c->elide[i] = e;
    }
    return CPU_OK;
}

/* emission */
static void fixup_blk(comp *c, uint32_t *site, int32_t blk, int kind) {
    if (!comp_grow((void **)&c->fx, &c->fxcap, c->nfx + 1, sizeof *c->fx)) { A->full = true; return; }
    c->fx[c->nfx++] = (fixup){ site, blk, (uint8_t)kind };
}
static void exit_to(comp *c, uint32_t *site, uint64_t rip, int kind) {
    if (!comp_grow((void **)&c->ex, &c->excap, c->nex + 1, sizeof *c->ex)) { A->full = true; return; }
    c->ex[c->nex++] = (extex){ site, rip, (uint8_t)kind };
}
static void go(comp *c, uint64_t rip, int32_t bi, int32_t next) { /* unconditional */
    if (bi >= 0 && bi == next) return;
    uint32_t *s = A->p;
    a_b(A, 0);
    if (bi >= 0) fixup_blk(c, s, bi, 0); else exit_to(c, s, rip, 0);
}
static void go_cond(comp *c, uint64_t rip, int32_t bi) { /* previous word is a b.cond/cbz */
    if (bi >= 0) fixup_blk(c, A->p - 1, bi, 1); else exit_to(c, A->p - 1, rip, 1);
}
static void emit_lookup(comp *c, bool call) { /* x9 = target */
    a_ldst(A, 8, true, 12, R_CTX, CTX(jcache), 17);
    a_rrr_sh(A, I_EOR, 1, 13, 9, 9, SH_LSR, 4);
    a_rrr_sh(A, I_EOR, 1, 13, 13, 9, SH_LSR, 18);
    a_bfm(A, 1, 0x53000000u, 13, 13, 60, JC_BITS_DEFAULT - 1);  /* ubfiz #4,#jc_bits */
    a_rrr(A, I_ADD, 1, 12, 12, 13);
    EM(0xA9400000u | 15u << 10 | 12u << 5 | 14u);        /* ldp x14,x15,[x12] */
    a_rrr(A, I_SUB, 1, 14, 14, 9);
    a_cbz(A, 1, true, 14, 0); exit_to(c, A->p - 1, 0, 4);
    EM(call ? A_BLR(15) : A_BR(15));
}
static void emit_call_prep(comp *c, uint64_t ret, uint32_t **adr) {
    a_movi(A, 9, ret);
    emit_push(c, 9, true);
    *adr = A->p;
    EM(0x10000000u | 10u); /* adr x10, cont (patched) */
    a_addsub_imm(A, 1, true, false, R_SHADOW, R_SHADOW, 16);
    uint32_t e; a_logimm(0x10000, 1, &e);
    a_and_imm(A, 1, 0x32000000u, R_SHADOW, R_SHADOW, e);
    EM(0xA9000000u | 10u << 10 | (uint32_t)R_SHADOW << 5 | 9u);
}
static void patch_adr(uint32_t *site, const uint32_t *to) {
    int64_t d = (to - site) * 4;
    *site |= (uint32_t)(d & 3) << 29 | ((uint32_t)(d >> 2) & 0x7ffff) << 5;
}
static void emit_ret(comp *c, int64_t imm) {
    emit_pop(c, 9);
    if (imm) { if (imm < 4096) a_addsub_imm(A, 1, false, false, R_SP, R_SP, (uint32_t)imm); else { a_movi(A, 10, (uint64_t)imm); a_rrr(A, I_ADD, 1, R_SP, R_SP, 10); } }
    EM(0xA9400000u | 11u << 10 | (uint32_t)R_SHADOW << 5 | 10u);
    a_rrr(A, I_SUB, 1, 10, 10, 9);
    a_cbz(A, 1, true, 10, 0); exit_to(c, A->p - 1, 0, 3);
    a_addsub_imm(A, 1, false, false, R_SHADOW, R_SHADOW, 16);
    EM(A_RET(11));
}
static void emit_term(comp *c, const block *b, const x86_insn *in, int32_t next) {
    bool is_trap = in->op == X_INT3 || in->op == X_INT || in->op == X_UD2 || in->op == X_INVALID;
    if ((c->live & FL_C) || in->op == X_JMPI || is_trap || c->a->cfg.no_abi) set_canon(c);
    switch (in->op) {
    case X_JMP: go(c, b->succ[0], b->si[0], next); break;
    case X_JCC: {
        if ((in->cc >> 1) == 5) { pf_to_reg(c, 12); a_cbz(A, 0, in->cc & 1, 12, 0); } /* JP taken if bit==0, JNP if 1 */
        else { int cc = cond_of(c, in->cc); if (c->live & FL_C) set_canon(c); a_bcc(A, cc, 0); }
        go_cond(c, b->succ[1], b->si[1]);
        go(c, b->succ[0], b->si[0], next);
        break;
    }
    case X_JRCXZ:
        a_cbz(A, in->addr32 ? 0 : 1, false, H(CPU_RCX), 0);
        go_cond(c, b->succ[1], b->si[1]); go(c, b->succ[0], b->si[0], next);
        break;
    case X_CALL: {
        uint32_t *adr;
        emit_call_prep(c, b->end, &adr);
        uint32_t *s = A->p;
        EM(0x94000000u);
        int32_t t = -1;
        for (uint32_t lo = 0, hi = c->nb; lo < hi;) { uint32_t m = (lo + hi) / 2; if (c->b[m].rip == (uint64_t)in->imm) { t = (int32_t)m; break; } if (c->b[m].rip < (uint64_t)in->imm) lo = m + 1; else hi = m; }
        if (t >= 0) fixup_blk(c, s, t, 0); else exit_to(c, s, (uint64_t)in->imm, 2);
        if (!A->full) patch_adr(adr, A->p);
        go(c, b->succ[0], b->si[0], next);
        break;
    }
    case X_CALLI: {
        uint32_t *adr;
        int r = emit_rd64(c, in, 11);
        if (r != 11) a_mov(A, 1, 11, r);
        emit_call_prep(c, b->end, &adr);
        a_mov(A, 1, 9, 11);
        emit_lookup(c, true);
        if (!A->full) patch_adr(adr, A->p);
        go(c, b->succ[0], b->si[0], next);
        break;
    }
    case X_JMPI: { int r = emit_rd64(c, in, 9); if (r != 9) a_mov(A, 1, 9, r); emit_lookup(c, false); break; }
    case X_RET: emit_ret(c, in->nops ? in->imm : 0); break;
    case X_INT3: a_b(A, 0); cold_exit(c, A->p - 1, 0, CPU_ERR_TRAP, in->rip, 3); break;
    case X_INT: a_b(A, 0); cold_exit(c, A->p - 1, 0, CPU_ERR_TRAP, in->rip, (uint64_t)in->imm); break;
    case X_UD2: a_b(A, 0); cold_exit(c, A->p - 1, 0, CPU_ERR_TRAP, in->rip, 6); break;
    default: a_b(A, 0); cold_exit(c, A->p - 1, 0, (cpu_status)in->imm, in->rip, 0); break; /* X_INVALID */
    }
}
static void note_pc(comp *c) {
    if (!comp_grow((void **)&c->pm, &c->pmcap, c->npm + 1, sizeof *c->pm)) { A->full = true; return; }
    c->pm[c->npm++] = (pend_ent){ c->cur->rip, A->p };
}
static const uint32_t *reach_l(cpu_aot *a, uint32_t *site, const uint32_t *to) {
    pthread_mutex_lock(&a->pmu);
    const uint32_t *r = reach(a, site, to);
    if (r && r != to) a->st.cross_slab++;
    pthread_mutex_unlock(&a->pmu);
    return r;
}
static void kill_known(comp *c, const x86_insn *in) {
    if (in->op == X_MOV && in->o[0].kind == O_GPR && in->o[1].kind == O_IMM && in->opsize >= 4) {
        c->known |= (uint16_t)(1u << in->o[0].reg);
        c->kval[in->o[0].reg] = in->opsize == 8 ? (uint64_t)in->imm : (uint32_t)in->imm;
        return;
    }
    for (int i = 0; i < in->nops; i++)
        if (in->o[i].kind == O_GPR && (i == 0 || in->op == X_XCHG || in->op == X_XADD || in->op == X_MULX)) c->known &= (uint16_t)~(1u << in->o[i].reg);
    switch (in->op) {
    case X_LEAVE: c->known &= (uint16_t)~((1u << CPU_RSP) | (1u << CPU_RBP)); break;
    case X_PUSH: case X_POP: case X_PUSHF: case X_POPF: c->known &= (uint16_t)~(1u << CPU_RSP); break;
    case X_MUL: case X_IMUL: case X_DIV: case X_IDIV: case X_CBW: case X_CWD: case X_CPUID: case X_RDTSC: case X_RDTSCP: case X_XGETBV: case X_CMPXCHG:
    case X_CMPXCHG16B: case X_CMPXCHG8B: case X_PCMPESTRI: case X_PCMPISTRI: case X_MOVS: case X_STOS: c->known = 0; break;
    default: break;
    }
}
static cpu_status emit_region(comp *c, uint64_t entry) {
    cpu_aot *a = c->a;
    (void)entry;
    c->nfx = c->ncx = c->nex = c->nlit = c->npm = 0; c->st_mem = c->st_elided = 0;
    for (uint32_t bi = 0; bi < c->nb; bi++) {
        block *b = &c->b[bi];
        int32_t next = bi + 1 < c->nb ? (int32_t)bi + 1 : -1;
        b->host = A->p;
        c->fk = FK_SUB; c->pf_bit = false; c->known = 0; c->hi_zero = 0; c->rip_base_ok = false;
        for (uint32_t k = 0; k < b->n; k++) {
            uint32_t ix = c->order[b->first + k];
            const x86_insn *in = &c->in[ix];
            c->cur = in; c->live = c->fl_after[ix]; c->hi_live = c->hi_after[ix];
            c->cur_elide = c->elide[ix]; c->bad = false; c->vt = 0;
            if (mem_real(in) && !in->lock) { c->st_mem++; c->st_elided += c->cur_elide || a->cfg.tso == CPU_TSO_NONE; }
            note_pc(c);
            if (is_term(in->op)) {
                emit_term(c, b, in, next);
                if (c->bad) { mk_err(c, CPU_ERR_UNKNOWN_OP, in->rip, (const uint8_t *)(uintptr_t)in->rip, in->len, "unimplemented form"); return CPU_ERR_UNKNOWN_OP; }
                continue;
            }
            uint32_t *save = A->p; uint32_t ncx = c->ncx, nlit = c->nlit;
            bool save_rb = c->rip_base_ok; uint64_t save_rbv = c->rip_base;
            fkind save_fk = c->fk; bool save_pfb = c->pf_bit;
            bool ok = op_is_vec(in->op) ? lower_vec(c, in) : lower_int(c, in);
            if ((!ok || c->bad) && !A->full) {
                cpu_status s = mk_err(c, CPU_ERR_UNKNOWN_OP, in->rip, (const uint8_t *)(uintptr_t)in->rip, in->len, "unimplemented form");
                if (!a->cfg.lazy_unknown) return s;
                A->p = save; c->ncx = ncx; c->nlit = nlit;
                c->rip_base_ok = save_rb; c->rip_base = save_rbv;
                c->fk = save_fk; c->pf_bit = save_pfb;
                set_canon(c);
                a_b(A, 0); cold_exit(c, A->p - 1, 0, CPU_ERR_UNKNOWN_OP, in->rip, 0);
            }
            kill_known(c, in);
            if (k + 1 == b->n) { /* fallthrough edge */
                if (b->fl_out & FL_C) set_canon(c);
                go(c, b->succ[0], b->si[0], next);
            }
        }
        if (A->full) return CPU_ERR_JIT_FULL;
    }
    c->hot_end = A->p;
    /* cold exits */
    for (uint32_t i = 0; i < c->ncx; i++) {
        coldex *x = &c->cx[i];
        if (A->full) return CPU_ERR_JIT_FULL;
        ptrdiff_t d = A->p - x->site;
        if (x->kind == 0) *x->site |= (uint32_t)d & 0x3ffffff; else *x->site |= ((uint32_t)d & 0x7ffff) << 5;
        if (x->aux != ~0ull) { a_movi32(A, 9, x->status); a_movi(A, 11, x->aux); } else a_movi32(A, 11, 0);
        a_movi(A, 10, x->rip);
        a_b(A, (int)(a->s_exit_err - A->p));
    }
    /* external exits */
    uint32_t *disp = NULL, *disp_miss = NULL;
    for (uint32_t i = 0; i < c->nex; i++) {
        extex *x = &c->ex[i];
        if (A->full) return CPU_ERR_JIT_FULL;
        if (x->kind == 3) {
            if (!disp) { disp = A->p; a_b(A, (int)(a->s_dispatch - A->p)); }
            *x->site |= ((uint32_t)(disp - x->site) & 0x7ffff) << 5;
            continue;
        }
        if (x->kind == 4) {
            if (!disp_miss) { disp_miss = A->p; a_b(A, (int)(a->s_dispatch_miss - A->p)); }
            *x->site |= ((uint32_t)(disp_miss - x->site) & 0x7ffff) << 5;
            continue;
        }
        blk_ent *t = ht_find(a, x->rip);
        const uint32_t *th = t ? reach_l(a, x->site, t->host) : NULL; /* NULL: not compiled, or no veneer space: link lazily */
        if (th && x->kind != 1) { *x->site |= (uint32_t)(th - x->site) & 0x3ffffff; a->st.chained++; continue; }
        uint32_t *stub = A->p, *site = x->site;
        if (x->kind == 1) *x->site |= ((uint32_t)(stub - x->site) & 0x7ffff) << 5; else *x->site |= (uint32_t)(stub - x->site) & 0x3ffffff;
        if (th) { a_b(A, (int)(th - A->p)); a->st.chained++; continue; }
        if (x->kind == 1) { site = A->p; EM(A_NOP); }
        uint32_t *adr = A->p;
        EM(0x10000000u | 10u);
        if (A->full) return CPU_ERR_JIT_FULL;
        patch_adr(adr, site);
        a_movi(A, 9, x->rip);
        a_b(A, (int)(a->s_link - A->p));
        if (a->npend == a->pend_cap) {
            size_t n = a->pend_cap ? a->pend_cap * 2 : 1024;
            pend_ent *p = realloc(a->pend, n * sizeof *p);
            if (!p) return CPU_ERR_NOMEM;
            a->pend = p; a->pend_cap = n;
        }
        a->pend[a->npend++] = (pend_ent){ x->rip, site };
    }
    for (uint32_t i = 0; i < c->nfx; i++) {
        fixup *f = &c->fx[i];
        ptrdiff_t d = c->b[f->blk].host - f->site;
        if (f->kind == 0) *f->site |= (uint32_t)d & 0x3ffffff; else *f->site |= ((uint32_t)d & 0x7ffff) << 5;
    }
    /* literal pool */
    while (((uintptr_t)A->p & 15) && c->nlit) EM(A_NOP);
    uint32_t *pool = A->p;
    for (uint32_t i = 0; i < c->nlit; i++) {
        uint32_t *at = NULL;
        for (uint32_t *q = pool; q < A->p; q += 4) if (!memcmp(q, c->lit[i].b, 16)) { at = q; break; }
        if (!at) { at = A->p; uint32_t w[4]; memcpy(w, c->lit[i].b, 16); for (int k = 0; k < 4; k++) EM(w[k]); }
        if (A->full) return CPU_ERR_JIT_FULL;
        *c->lit[i].site |= ((uint32_t)(at - c->lit[i].site) & 0x7ffff) << 5;
    }
    if (A->full) return CPU_ERR_JIT_FULL;
    if (A->p - A->start > (1 << 18) - 64) return mk_err(c, CPU_ERR_INTERNAL, entry, NULL, 0, "region exceeds 1 MiB branch reach");
    return CPU_OK;
}

cpu_status region_compile(comp *c, uint64_t rip, cpu_error *err) {
    cpu_error dummy;
    c->err = err ? err : &dummy;
    memset(c->err, 0, sizeof *c->err);
    cpu_status s = explore(c, rip);
    if (s) { if (!c->err->status) { c->err->status = s; c->err->rip = rip; } return s; }
    if ((s = build_blocks(c, rip)) || ((void)liveness(c), s = escape_pass(c, rip))) { c->err->status = s; return s; }
    cpu_aot *a = c->a;
    size_t pd = a->npend;
    uint64_t ch = a->st.chained, cross = a->st.cross_slab;
    for (;;) {
        bool fresh = a->cs->cur == a->cs->stubs_end;
        c->as = (asmb){ a->cs->cur, a->cs->cur, a->cs->limit, false };
        s = emit_region(c, rip);
        if (!s && !map_add(a, a->cs, A->start, (uint32_t)(c->hot_end - A->start), c->pm, c->npm)) s = CPU_ERR_NOMEM;
        if (!s) break;
        a->npend = pd; a->st.chained = ch; a->st.cross_slab = cross;
        if (s == CPU_ERR_JIT_FULL && !fresh && slab_new(a)) continue;
        if (s == CPU_ERR_JIT_FULL) mk_err(c, s, rip, NULL, 0, "JIT code cache exhausted");
        else if (!c->err->status) { c->err->status = s; c->err->rip = rip; }
        return s;
    }
    sys_icache_invalidate(A->start, (size_t)(A->p - A->start) * 4);
    if (!c->a->cfg.lazy_unknown || !c->err->status) memset(c->err, 0, sizeof *c->err);
    uint64_t bytes = 0;
    for (uint32_t i = 0; i < c->nb; i++) {
        if (!ht_put(a, c->b[i].rip, c->b[i].host, c->b[i].fl_in, c->b[i].hi_in)) return c->err->status = CPU_ERR_NOMEM;
        bytes += c->b[i].end - c->b[i].rip;
    }
    a->st.piece_exits += piece_exits(c);
    a->st.regions++; a->st.blocks += c->nb; a->st.guest_insns += c->nin; a->st.guest_bytes += bytes;
    a->st.host_bytes += (uint64_t)(A->p - A->start) * 4; a->st.mem_total += c->st_mem; a->st.mem_elided += c->st_elided;
    a->cs->cur = A->p;
    memset(c->err, 0, sizeof *c->err);
    return CPU_OK;
}
