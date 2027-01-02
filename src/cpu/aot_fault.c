/* Fault multiplexer: split-access backpatching, the embedder's fault callback, and guest exceptions with exact RIPs.
 * One core (fault_core) with three drivers: a pool of Mach EXC_BAD_ACCESS server threads, a SIGBUS/SIGSEGV handler, cpu_aot_fault().
 * The core takes only locks whose holders never touch faulting memory (g_list_mu, pmu) and reads guest memory through the kernel. */
#define _DARWIN_C_SOURCE
#include "aot_int.h"
#include "xn_direct_copy.h"
#include "xn_waketrace.h"
#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <mach/exception.h>
#include <mach/ndr.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ucontext.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    uint64_t x[32];          /* x[31]: XZR */
    uint64_t sp, pc;
    __uint128_t v[32];
    bool have_v, put_v;      /* vector state is fetched only for emulation */
    uint32_t thread;
    ucontext_t *uc;          /* signal driver */
} fregs;
static bool need_v(fregs *r) {
    if (r->have_v) return true;
    if (r->uc) { memcpy(r->v, r->uc->uc_mcontext->__ns.__v, sizeof r->v); return r->have_v = true; }
    arm_neon_state64_t n; mach_msg_type_number_t c = ARM_NEON_STATE64_COUNT;
    if (thread_get_state(r->thread, ARM_NEON_STATE64, (thread_state_t)&n, &c) != KERN_SUCCESS) return false;
    memcpy(r->v, n.__v, sizeof r->v);
    return r->have_v = true;
}

/* arm64 load/store decoder: the forms the translator emits */
enum { MO_NONE, MO_LD, MO_ST, MO_LDP, MO_STP, MO_RMW, MO_CAS, MO_CASP };
typedef struct { int kind, size, rt, rt2, rn, rs, op; bool vec; int wb; int64_t off; uint64_t ea; uint32_t bytes; } mop;
static mop decode(uint32_t w, const fregs *r) {
    mop m; memset(&m, 0, sizeof m);
    unsigned l = w >> 30, opc = w >> 22 & 3;
    m.rt = (int)(w & 31); m.rn = (int)(w >> 5 & 31); m.rs = (int)(w >> 16 & 31); m.size = 1 << l;
    m.vec = w >> 26 & 1;
    uint64_t base = m.rn == 31 ? r->sp : r->x[m.rn];
    bool single = false;
    if ((w & 0x3B000000u) == 0x39000000u) { /* unsigned immediate */
        unsigned sh = m.vec && (opc & 2) ? 4 : l;
        m.off = (int64_t)(w >> 10 & 0xfff) << sh; single = true;
    } else if ((w & 0x3B200000u) == 0x38000000u && (w >> 10 & 3) != 2) { /* unscaled / post / pre */
        m.off = (int32_t)(w << 11) >> 23; m.wb = (int)(w >> 10 & 3); single = true;
    } else if ((w & 0x3B200C00u) == 0x38200800u) { /* register offset */
        unsigned opt = w >> 13 & 7, sh = w >> 12 & 1 ? (m.vec && (opc & 2) ? 4 : l) : 0;
        uint64_t i = r->x[m.rs];
        i = opt == 2 ? (uint32_t)i : opt == 6 ? (uint64_t)(int64_t)(int32_t)i : i;
        m.off = (int64_t)(i << sh); single = true;
    } else if ((w & 0x3B200C00u) == 0x38200000u && !m.vec) { /* LSE */
        m.kind = MO_RMW; m.op = (int)(w >> 12 & 15);
    } else if ((w & 0x3FA07C00u) == 0x08A07C00u) { m.kind = MO_CAS; }
    else if ((w & 0xBFA07C00u) == 0x08207C00u) { m.kind = MO_CASP; m.size = l & 1 ? 8 : 4; }
    else if ((w & 0x3FFFFC00u) == 0x08DFFC00u) { m.kind = MO_LD; }
    else if ((w & 0x3FFFFC00u) == 0x089FFC00u) { m.kind = MO_ST; }
    else if ((w & 0x3F200C00u) == 0x19000000u && opc < 2) { m.kind = opc ? MO_LD : MO_ST; m.off = (int32_t)(w << 11) >> 23; }
    else if ((w & 0x3A000000u) == 0x28000000u && (w >> 23 & 3)) { /* pair */
        unsigned sh = m.vec ? 2 + l : 2 + (l >> 1);
        m.kind = w >> 22 & 1 ? MO_LDP : MO_STP; m.size = 1 << sh; m.rt2 = (int)(w >> 10 & 31);
        m.off = (int64_t)((int32_t)(w << 10) >> 25) * m.size;
        int mode = (int)(w >> 23 & 3); m.wb = mode == 2 ? 0 : mode;
        if ((!m.vec && l == 1) || l == 3) m.kind = MO_NONE;
    }
    if (single) {
        if (m.vec) { if (opc & 2) { m.size = 16; if (l) return m; } m.kind = opc & 1 ? MO_LD : MO_ST; }
        else { if (opc >= 2) return m; /* sign-extending loads are never emitted */ m.kind = opc ? MO_LD : MO_ST; }
    }
    m.ea = m.wb == 1 ? base : base + (uint64_t)m.off;
    m.bytes = (uint32_t)m.size * (m.kind == MO_LDP || m.kind == MO_STP || m.kind == MO_CASP ? 2u : 1u);
    return m;
}
static void setx(fregs *r, int i, uint64_t v) { if (i != 31) r->x[i] = v; }
static void writeback(fregs *r, const mop *m) {
    if (!m->wb) return;
    if (m->rn == 31) r->sp += (uint64_t)m->off; else r->x[m->rn] += (uint64_t)m->off;
}
/* Perform the access on `buf` (BY_HAND: a host alias of the operand) and update registers. */
static bool emulate(fregs *r, const mop *m, uint8_t *p) {
    uint64_t t = 0, o = 0;
    size_t n = (size_t)m->size;
    if (m->vec && !need_v(r)) return false;   /* never store or put back registers nobody read */
    __asm__ volatile("dmb ish");
    switch (m->kind) {
    case MO_LD: case MO_LDP:
        for (int i = 0; i < (m->kind == MO_LDP ? 2 : 1); i++) {
            int rt = i ? m->rt2 : m->rt;
            if (m->vec) { __uint128_t q = 0; memcpy(&q, p + (size_t)i * n, n); r->v[rt] = q; r->put_v = true; continue; }
            t = 0;
            uint8_t *q = p + (size_t)i * n;
            if ((uintptr_t)q & (n - 1)) memcpy(&t, q, n);
            else switch (n) {
            case 1: t = __atomic_load_n(q, __ATOMIC_ACQUIRE); break;
            case 2: t = __atomic_load_n((uint16_t *)(void *)q, __ATOMIC_ACQUIRE); break;
            case 4: t = __atomic_load_n((uint32_t *)(void *)q, __ATOMIC_ACQUIRE); break;
            case 8: t = __atomic_load_n((uint64_t *)(void *)q, __ATOMIC_ACQUIRE); break;
            }
            setx(r, rt, t);
        }
        break;
    case MO_ST: case MO_STP:
        for (int i = 0; i < (m->kind == MO_STP ? 2 : 1); i++) {
            int rt = i ? m->rt2 : m->rt;
            uint8_t *q = p + (size_t)i * n;
            if (m->vec) memcpy(q, &r->v[rt], n);
            else if ((uintptr_t)q & (n - 1)) memcpy(q, &r->x[rt], n);
            else switch (n) {
            case 1: __atomic_store_n(q, (uint8_t)r->x[rt], __ATOMIC_RELEASE); break;
            case 2: __atomic_store_n((uint16_t *)(void *)q, (uint16_t)r->x[rt], __ATOMIC_RELEASE); break;
            case 4: __atomic_store_n((uint32_t *)(void *)q, (uint32_t)r->x[rt], __ATOMIC_RELEASE); break;
            case 8: __atomic_store_n((uint64_t *)(void *)q, r->x[rt], __ATOMIC_RELEASE); break;
            }
        }
        break;
#define RMW(T) do { T *q = (T *)(void *)p, v = (T)r->x[m->rs], old = __atomic_load_n(q, __ATOMIC_RELAXED), nw; \
        do { switch (m->op) { case 0: nw = (T)(old + v); break; case 1: nw = (T)(old & (T)~v); break; case 2: nw = old ^ v; break; case 3: nw = old | v; break; case 8: nw = v; break; default: return false; } \
        } while (!__atomic_compare_exchange_n(q, &old, nw, false, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)); t = old; } while (0)
#define CAS(T) do { T *q = (T *)(void *)p, e = (T)r->x[m->rs]; __atomic_compare_exchange_n(q, &e, (T)r->x[m->rt], false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); o = e; } while (0)
    case MO_RMW:
        if ((uintptr_t)p & (n - 1)) return false;
        switch (n) { case 1: RMW(uint8_t); break; case 2: RMW(uint16_t); break; case 4: RMW(uint32_t); break; default: RMW(uint64_t); break; }
        setx(r, m->rt, t); break;
    case MO_CAS:
        if ((uintptr_t)p & (n - 1)) return false;
        switch (n) { case 1: CAS(uint8_t); break; case 2: CAS(uint16_t); break; case 4: CAS(uint32_t); break; default: CAS(uint64_t); break; }
        setx(r, m->rs, o); break;
    case MO_CASP: {
        if (n != 8 || ((uintptr_t)p & 15) || m->rs > 29 || m->rt > 29) return false;
        __uint128_t e = (__uint128_t)r->x[m->rs + 1] << 64 | r->x[m->rs], d = (__uint128_t)r->x[m->rt + 1] << 64 | r->x[m->rt];
        __atomic_compare_exchange_n((__uint128_t *)(void *)p, &e, d, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
        r->x[m->rs] = (uint64_t)e; r->x[m->rs + 1] = (uint64_t)(e >> 64);
        break;
    }
    default: return false;
    }
    __asm__ volatile("dmb ish");
    writeback(r, m);
    r->pc += 4;
    return true;
}
/* Split plain access once the stub pool is used up: through the kernel, so it cannot fault here. False: memory really is inaccessible. */
static bool emulate_split(fregs *r, const mop *m) {
    uint8_t buf[32];
    mach_vm_size_t got = 0;
    if (m->kind != MO_LD && m->kind != MO_ST) return false;
    if (m->kind == MO_LD && (mach_vm_read_overwrite(mach_task_self(), m->ea, m->bytes, (mach_vm_address_t)buf, &got) || got != m->bytes)) return false;
    if (!emulate(r, m, buf)) return false;
    if (m->kind == MO_ST && mach_vm_write(mach_task_self(), m->ea, (vm_offset_t)buf, m->bytes)) { r->pc -= 4; return false; }
    return true;
}

/* Hot sites and pages are hints only. Recheck permissions,
 * alias and ownership for each access. Use the same decoder and atomic
 * operation as a Mach fault, including the CAS result in Rs. */
typedef struct { fregs regs; mop op; } scalar_access;

static bool reads(const mop *m) { return m->kind == MO_LD || m->kind == MO_LDP; }
/* A plain load or store with a register offset, as the translator writes it: X register, shifted by nothing or by the size. */
static bool reg_offset(uint32_t w) { return (w & 0x3B20EC00u) == 0x38206800u; }
/* Under the processor's own order (HW) most accesses are plain ones: whole vectors, pairs of them, register offsets. */
static bool plain_site(const cpu_aot *a, uint32_t w, const mop *m) {
    if (a->cfg.tso != CPU_TSO_HW || !a->cfg.try_scalar || m->rn == 31 || m->wb || m->bytes > 32) return false;
    if (m->kind == MO_LDP || m->kind == MO_STP) return m->vec;
    if (m->kind != MO_LD && m->kind != MO_ST) return false;
    return (w & 0x3B000000u) == 0x39000000u || (w & 0x3B200C00u) == 0x38000000u || reg_offset(w);
}
static bool scalar_site(const cpu_aot *a, uint32_t w, const mop *m) {
    if (plain_site(a, w, m)) return true;
    if (m->vec || m->rn == 31 || m->wb || m->bytes > 8) return false;
    if (m->kind == MO_CAS) return true;
    if (m->kind == MO_RMW) return m->op <= 3 || m->op == 8;
    if (m->kind != MO_LD && m->kind != MO_ST) return false;
    return (w & 0x3fe00c00u) == 0x19400000u || (w & 0x3fe00c00u) == 0x19000000u ||
           (w & 0x3ffffc00u) == 0x08dffc00u || (w & 0x3ffffc00u) == 0x089ffc00u;
}

/* A plain load / store need not be aligned (emulate copies bytewise; the embedder keeps it inside one unit).
 * Atomics keep natural alignment: emulate refuses them otherwise and perform_scalar would abort. */
static bool scalar_align_ok(const mop *m) {
    return !(m->ea & (m->bytes - 1)) || reads(m) || m->kind == MO_ST || m->kind == MO_STP;
}

/* repairs
 * LDAPUR, STLUR, LDAR and STLR fault when they cross a 16-byte line. backpatch() then moves the access out of line for ever, and a
 * scalar stub ends in the same code. Most passes through such a place cross nothing: they run the ordered instruction itself. For a
 * pass that crosses, a barrier beside one plain access keeps the order too, but it holds up the core until all earlier stores are out.
 * - A load reads plainly, then reads the same bytes again with ordered loads. Two reads of one byte never go back in time, so what
 *   comes after the second read also comes after the first.
 * - Half of a vector at a multiple of 4 goes in two ordered stores of 4 bytes, which wait for nothing. No element is cut: one of 8
 *   bytes would lie at a multiple of 8, and such a half never crosses.
 * - Any other store stays one instruction, so that other threads see it whole wherever they did before: never torn inside a 64-byte line
 *   on this processor, though AMD promises that only inside 8 aligned bytes. It waits behind a
 *   load-acquire that itself waits behind a store-release: everything before the STLUR comes before it, it comes before the LDAR (which
 *   is why that is not an LDAPR), and the LDAR before everything after it. Both touch only the thread's own host stack: 8 free bytes
 *   below its top, and its top.
 * - Across a 4 KiB unit every store stays one instruction: the part on the next page may fault, and then none of it may be written.
 * X17 is the only register used: no writer of an ordered access keeps a value in it (aot_gpr.c: only to build an address). */
enum { REP_WORDS = 24, REP_T = 17 };
static void rep_to(asmb *b, const uint32_t *to) { em(b, 0x14000000u | ((uint32_t)(to - b->p) & 0x3ffffffu)); }
static void rep_add(asmb *b, int n, int off) { a_addsub_imm(b, 1, off < 0, false, REP_T, n, (uint32_t)(off < 0 ? -off : off)); }
static bool ordered_plain(uint32_t w) {
    return (w & 0x3FFFFC00u) == 0x08DFFC00u || (w & 0x3FFFFC00u) == 0x089FFC00u ||
           (w & 0x3FE00C00u) == 0x19400000u || (w & 0x3FE00C00u) == 0x19000000u;
}
/* The store w at p is one half of a 16-byte vector: split_v (aot_gpr.c) writes FMOV T_S, d; UMOV T_D, v.d[1]; STLUR T_S; STLUR T_D. */
static bool vector_half(const uint32_t *p, uint32_t w) {
    if ((w & 0xFFE00C00u) != 0xD9000000u || ((w & 31) != 10 && (w & 31) != 11)) return false;
    const uint32_t *f = p - ((w & 31) == 10 ? 2 : 3);
    return (f[0] & 0xFFFFFC1Fu) == 0x9E66000Au && f[1] == v_umov(3, 11, (int)(f[0] >> 5 & 31), 1);
}
/* The code for w out of line, at most REP_WORDS, back to next. */
static void repair(asmb *b, uint32_t w, const uint32_t *next, bool half) {
    const int s = 1 << (w >> 30), n = (int)(w >> 5 & 31), t = (int)(w & 31);
    const bool un = (w & 0x3F200C00u) == 0x19000000u, ld = w >> 22 & 1;
    const int off = un ? (int32_t)(w << 11) >> 23 : 0;
    const uint32_t plain = (ld ? 0x38400000u : 0x38000000u) | (w & 0xC00003FFu) | ((uint32_t)off & 0x1ffu) << 12;   /* LDUR / STUR */
    if (!ordered_plain(w) || s == 1) { em(b, w); rep_to(b, next); return; }   /* a LOCK operation (keeps its alignment trap), or a byte */
    if (n == 31 || n == REP_T || t == REP_T) {
        em(b, ld ? plain : A_DMB_ISHST); em(b, ld ? A_DMB_ISHLD : plain); rep_to(b, next); return;
    }
    uint32_t m15, m8;
    a_logimm(15, 1, &m15); a_logimm(~7ull, 1, &m8);
    if (off) rep_add(b, n, off);
    a_and_imm(b, 1, 0x12000000u, REP_T, off ? REP_T : n, m15);
    rep_add(b, REP_T, s - 1);
    a_tbz(b, true, REP_T, 4, 3);                     /* x17: 16 to 14 + s where it crosses */
    em(b, w); rep_to(b, next);
    if (ld) {
        if (off) rep_add(b, n, off);
        a_and_imm(b, 1, 0x12000000u, REP_T, off ? REP_T : n, m8);
        em(b, plain);                                                              /* may write n */
        em(b, 0xD9400000u | (uint32_t)REP_T << 5 | 31u);                       /* LDAPUR xzr, [x17] */
        em(b, 0xD9400000u | 8u << 12 | (uint32_t)REP_T << 5 | 31u);            /* LDAPUR xzr, [x17, #8] */
        rep_to(b, next); return;
    }
    if (half && off + 4 <= 255) {
        const uint32_t lo = 0x99000000u | (uint32_t)n << 5;                        /* STLUR w, [n, #..] */
        a_tbz(b, false, REP_T, 0, 9); a_tbz(b, false, REP_T, 1, 8);                /* 19: 12 bytes into the line. To the whole store */
        rep_add(b, n, off + 7); a_ubfx(b, 1, REP_T, REP_T, 4, 8); a_cbz(b, 1, false, REP_T, 5);   /* its last byte begins a 4 KiB unit's first line */
        em(b, lo | ((uint32_t)off & 0x1ffu) << 12 | (uint32_t)t);
        a_lsr_i(b, 1, REP_T, t, 32);
        em(b, lo | ((uint32_t)(off + 4) & 0x1ffu) << 12 | (uint32_t)REP_T);
        rep_to(b, next);
    }
    em(b, 0xD9000000u | (0x1ffu & (uint32_t)-8) << 12 | 31u << 5 | 31u);   /* STLUR xzr, [sp, #-8] */
    em(b, 0xC8DFFC00u | 31u << 5 | (uint32_t)REP_T);   /* LDAR x17, [sp] */
    em(b, plain);
    rep_to(b, next);
}
/* What lies out of line at pc. Its place in the game's code still leads here (not to a scalar stub made since): own. */
static bool out_of_line(cpu_aot *a, const slab *s, const uint32_t *pc, rep_ent *e, bool *own) {
    pthread_mutex_lock(&a->pmu);
    const rep_ent *f = rep_find(s, pc);
    if (f) {
        *e = *f;
        *own = __atomic_load_n(f->site, __ATOMIC_ACQUIRE) == (0x14000000u | ((uint32_t)(s->slow_lo + f->at - f->site) & 0x3ffffffu));
    }
    pthread_mutex_unlock(&a->pmu);
    return f != NULL;
}

static void perform_scalar(void *arg, void *alias) {
    scalar_access *a = arg;
    if (!emulate(&a->regs, &a->op, alias)) abort(); /* scalar_site, aligned or a plain LD / ST (scalar_align_ok) */
}

static _Atomic uint8_t *scalar_heat(cpu_aot *a, const mop *op) {
    unsigned slot = (unsigned)(op->ea >> 14) & ((1u << SCALAR_PAGE_BITS) - 1);
    return &a->scalar_heat[!reads(op)][slot];
}

static bool try_byte_store(cpu_aot *a, const mop *m, const fregs *r) {
    if (m->kind != MO_ST || m->vec || m->bytes != 1 || !a->cfg.try_store8) return false;
    __asm__ volatile("dmb ish" ::: "memory");
    if (!a->cfg.try_store8(a->cfg.store_ctx, m->ea, (uint8_t)r->x[m->rt])) return false;
    __asm__ volatile("dmb ish" ::: "memory");
    return true;
}

static bool try_scalar(cpu_aot *a, uint32_t w, uint64_t *saved) {
    scalar_access x;
    memcpy(x.regs.x, saved, sizeof x.regs.x);
    x.regs.x[18] = x.regs.x[31] = x.regs.pc = x.regs.sp = 0;
    x.op = decode(w, &x.regs);
    /* The stub keeps V0 to V31 behind the 36 words of the rest. Only the one or two of this access are used. */
    __uint128_t *const v = (__uint128_t *)(void *)(saved + 36);
    x.regs.have_v = true; x.regs.put_v = false; x.regs.uc = NULL;
    if (x.op.vec) { x.regs.v[x.op.rt] = v[x.op.rt]; x.regs.v[x.op.rt2] = v[x.op.rt2]; }
    if (!scalar_site(a, w, &x.op) || (x.op.ea & (x.op.bytes - 1) && (!a->cfg.try_scalar || !scalar_align_ok(&x.op)))) return false;
    /* An unaligned piece across a 4 KiB unit is outside the embedder contract (cpu_aot.h try_scalar: one unit).
     * Send just this access to the hardware path (and Mach) without asking, and keep the page's heat: zeroing it here, as a
     * refusal does, would send the next 8 promoted accesses on the page to Mach too (a 0x31c stride crosses several times a page). */
    if (x.op.ea >> 12 != (x.op.ea + x.op.bytes - 1) >> 12) return false;
    if (try_byte_store(a, &x.op, &x.regs)) return true;
    if (!a->cfg.try_scalar)
        return a->cfg.try_store64(a->cfg.store_ctx, x.op.ea, x.regs.x[x.op.rt]);
    if (!a->cfg.try_scalar(a->cfg.store_ctx, x.op.ea, x.op.bytes, !reads(&x.op),
                           perform_scalar, &x)) {
        /* Leave pages that have become directly accessible on the hardware
         * path. Writes and reads can have different protection. A genuine
         * fault in the stub tail will train this entry again. */
        atomic_store_explicit(scalar_heat(a, &x.op), 0, memory_order_relaxed);
        return false;
    }
    if (x.op.vec) {
        if (reads(&x.op)) v[x.op.rt] = x.regs.v[x.op.rt];
        if (x.op.kind == MO_LDP) v[x.op.rt2] = x.regs.v[x.op.rt2];
        return true;
    }
    int result = x.op.kind == MO_CAS ? x.op.rs : x.op.rt;
    if (x.op.kind != MO_ST && result != 31) saved[result] = x.regs.x[result];
    return true;
}

/* cur: the word at pc now (w itself, or the B to its alignment split stub), replaced only if unchanged. */
static bool scalar_stub(cpu_aot *a, slab *s, uint32_t *pc, uint32_t cur, uint32_t w, const mop *m, uint64_t page) {
    bool done = false;
    pthread_mutex_lock(&a->pmu);
    if (__atomic_load_n(pc, __ATOMIC_ACQUIRE) != cur) goto out;
    /* The only operations that can fault in guest memory are in the repair at the end. */
    enum { HEAD = 124, FRAME = 800 };
    uint32_t *q = s->slow_cur;
    if (!rep_room(s, HEAD + REP_WORDS)) goto out;
    asmb b = { q, q, q + HEAD, false };
    jit_write(true);

    /* Bypass the C helper on ordinary pages. For sites which alternate
     * between protected pages use a relaxed byte hint, never a cached
     * permission or pointer. Stale or aliased entries are harmless. */
    em(&b, 0xa9bf47f0u); /* stp x16, x17, [sp, #-16]! */
    const uint32_t off = (uint32_t)llabs(m->off);
    if (reg_offset(w)) a_rrr_sh(&b, I_ADD, 1, 16, m->rn, m->rs, SH_LSL, w >> 12 & 1 ? __builtin_ctz((unsigned)m->size) : 0);
    else {
        a_addsub_imm(&b, 1, m->off < 0, false, 16, m->rn, off & 4095);
        if (off > 4095) a_addsub_imm(&b, 1, m->off < 0, false, 16, 16, off & ~4095u);
    }
    if (a->cfg.try_scalar) {
        a_ubfx(&b, 1, 16, 16, 14, SCALAR_PAGE_BITS);
        a_movi(&b, 17, (uintptr_t)a->scalar_heat[!reads(m)]);
        em(&b, 0x38706a30u); /* ldrb w16, [x17, x16] */
        a_lsr_i(&b, 0, 16, 16, SCALAR_HOT_SHIFT);
        a_cbz(&b, 0, true, 16, 3);
    } else {
        a_lsr_i(&b, 1, 16, 16, 14);
        a_movi(&b, 17, page);
        a_rrr(&b, I_EOR, 1, 16, 16, 17);
        a_cbz(&b, 1, false, 16, 3);
    }
    em(&b, 0xa8c147f0u); /* ldp x16, x17, [sp], #16 */
    a_b(&b, (int)(b.end - b.p));
    em(&b, 0xa8c147f0u);

    /* This is in the middle of an instruction. Preserve all temporaries,
     * including both halves of the split SIMD access, flags and LR. */
    a_addsub_imm(&b, 1, true, false, 31, 31, FRAME);
    for (int i = 0; i < 18; i += 2)
        em(&b, 0xa90003e0u | (uint32_t)i << 15 | (uint32_t)(i + 1) << 10 | (uint32_t)i);
    /* The helper reads operands from this GPR image and writes any
     * result back to it. Darwin reserves x18. Never use it as scratch. */
    for (int i = 19; i < 31; i += 2)
        em(&b, 0xa90003e0u | (uint32_t)i << 15 | (uint32_t)(i + 1) << 10 | (uint32_t)i);
    for (int i = 0; i < 32; i += 2)
        em(&b, 0xad0003e0u | (uint32_t)(18 + i) << 15 | (uint32_t)(i + 1) << 10 | (uint32_t)i);
    em(&b, A_MRS_NZCV(9)); em(&b, A_MRS_FPCR(10)); em(&b, 0xd53b442bu); /* mrs x11, fpsr */
    for (int i = 0; i < 3; ++i) a_ldst(&b, 8, false, 9 + i, 31, 256 + 8 * i, 17);
    a_ldst(&b, 8, true, 10, R_CTX, CTX(fpcr_host), 17); em(&b, A_MSR_FPCR(10));
    a_movi(&b, 0, (uintptr_t)a);
    a_movi(&b, 1, w);
    a_addsub_imm(&b, 1, false, false, 2, 31, 0);
    a_movi(&b, 16, (uintptr_t)try_scalar);
    a_ldst(&b, 4, true, 9, R_CTX, CTX(host_busy), 17);
    a_addsub_imm(&b, 0, false, false, 9, 9, 1);
    a_ldst(&b, 4, false, 9, R_CTX, CTX(host_busy), 17);
    em(&b, A_BLR(16));
    a_ldst(&b, 4, true, 9, R_CTX, CTX(host_busy), 17);
    a_addsub_imm(&b, 0, true, false, 9, 9, 1);
    a_ldst(&b, 4, false, 9, R_CTX, CTX(host_busy), 17);
    for (int i = 0; i < 3; ++i) a_ldst(&b, 8, true, 9 + i, 31, 256 + 8 * i, 17);
    em(&b, A_MSR_NZCV(9)); em(&b, A_MSR_FPCR(10)); em(&b, 0xd51b442bu); /* msr fpsr, x11 */
    for (int i = 0; i < 32; i += 2)
        em(&b, 0xad4003e0u | (uint32_t)(18 + i) << 15 | (uint32_t)(i + 1) << 10 | (uint32_t)i);
    for (int i = 19; i < 31; i += 2)
        em(&b, 0xa94003e0u | (uint32_t)i << 15 | (uint32_t)(i + 1) << 10 | (uint32_t)i);
    for (int i = 2; i < 18; i += 2)
        em(&b, 0xa94003e0u | (uint32_t)i << 15 | (uint32_t)(i + 1) << 10 | (uint32_t)i);
    a_cbz(&b, 0, false, 0, 4);
    em(&b, 0xa94007e0u); /* ldp x0, x1, [sp] */
    a_addsub_imm(&b, 1, false, false, 31, 31, FRAME);
    a_b(&b, (int)(pc + 1 - b.p));
    em(&b, 0xa94007e0u);
    a_addsub_imm(&b, 1, false, false, 31, 31, FRAME);
    a_b(&b, (int)(b.end - b.p));
    if (!b.full) {
        /* The access itself, as it stood in line, or repaired where it may cross 16 bytes. A LOCK operation keeps its alignment trap. */
        asmb t = { b.end, b.end, b.end + REP_WORDS, false };
        repair(&t, w, pc + 1, vector_half(pc, w));
        sys_icache_invalidate(q, (size_t)(t.p - q) * 4);
        rep_note(s, q, (uint32_t)(t.p - q), pc, w, true);
        __atomic_store_n(pc, 0x14000000u | ((uint32_t)(q - pc) & 0x3ffffff), __ATOMIC_RELEASE);
    }
    jit_write(false);
    if (!b.full) { sys_icache_invalidate(pc, 4); done = true; }
out:
    if (done) { a->st.scalar_promoted++; if (cur != w) a->st.bp_promoted++; }
    else a->st.scalar_stub_failed++;
    pthread_mutex_unlock(&a->pmu);
    return done;
}

/* Count a by-hand fault at a promotable site (this context only; no lock) and build its scalar stub on the threshold-th one.
 * Set associative on a hash of the host word: a hot loop of the game has about 100 such sites in more than 256 host words, so a
 * direct-mapped table lets colliding pairs reset each other's count for ever. A miss replaces the way with the fewest hits; a
 * promoted site frees its way. A failed stub keeps the count and retries on the next fault.
 * Counts are hints only: a lost or stale one changes only the time to promotion. */
static void count_scalar_fault(cpu_aot *a, cpu_ctx *c, slab *s, uint32_t *site, uint32_t cur, uint32_t sw, const mop *m,
                               uint64_t page) {
    const unsigned need = a->cfg.try_scalar ? 16u : 128u;
    const uint64_t key = (uint64_t)(uintptr_t)site, wi = key >> 2;
    __typeof__(&c->scalar_fault[0][0]) set = c->scalar_fault[(wi ^ wi >> 9 ^ wi >> 18) & (SCALAR_SETS - 1)], e = NULL;
    for (unsigned k = 0; k < SCALAR_WAYS && !e; k++) if (set[k].pc == key && set[k].page == page) e = &set[k];
    if (!e) {
        e = &set[0];
        for (unsigned k = 1; k < SCALAR_WAYS; k++) if (set[k].hits < e->hits) e = &set[k];
        e->pc = key; e->page = page; e->hits = 0;
    }
    if (++e->hits < need) return;
    if (scalar_stub(a, s, site, cur, sw, m, page)) { e->pc = 0; e->page = 0; e->hits = 0; }
    else e->hits = need - 1;   /* retry on the next fault here (bounded: one pmu round per by-hand fault, which is ~µs) */
}

/* core */
static bool backpatch(cpu_aot *a, slab *s, uint32_t *p, fregs *r, bool *emulated) {
    bool done = false;
    *emulated = false;
    pthread_mutex_lock(&a->pmu);
    const uint32_t w = __atomic_load_n(p, __ATOMIC_ACQUIRE);
    if ((w & 0xFC000000u) == 0x14000000u) done = true; /* another thread patched it while this fault was in flight */
    else if (ordered_plain(w)) {
        const bool ld = w >> 22 & 1, half = !ld && vector_half(p, w);
        uint32_t *q = s->slow_cur;
        if (p < s->slow_lo && rep_room(s, REP_WORDS)) {
            asmb b = { q, q, q + REP_WORDS, false };
            jit_write(true);
            repair(&b, w, p + 1, half);
            sys_icache_invalidate(q, (size_t)(b.p - q) * 4);
            rep_note(s, q, (uint32_t)(b.p - q), p, w, false);
            __atomic_store_n(p, 0x14000000u | ((uint32_t)(q - p) & 0x3ffffff), __ATOMIC_RELEASE);
            jit_write(false);
            sys_icache_invalidate(p, 4);
            a->st.align_patches++;
            a->st.align_kind[ld ? 0 : half ? 2 : 1][w >> 30]++;
            done = true;
        } else *emulated = true;
    }
    pthread_mutex_unlock(&a->pmu);
    if (*emulated) {
        mop m = decode(w, r);
        done = emulate_split(r, &m);
        if (done) { pthread_mutex_lock(&a->pmu); a->st.align_emulated++; pthread_mutex_unlock(&a->pmu); }
        /* Keep *emulated = true on failure so fault_core routes inaccessible unaligned pages to fault_cb. */
    }
    return done;
}
/* Names the path when a guest-owned fault is NOT handled. Async-signal-safe (write(2) only),
 * first 32 occurrences per process. Only guest-owned paths log (a != NULL); host faults that are not ours stay silent. */
static _Atomic unsigned g_fc_fail_logs;
static void fc_hex(char *b, int *n, uint64_t v) {
    static const char hx[] = "0123456789abcdef";
    b[(*n)++] = '0'; b[(*n)++] = 'x';
    for (int i = 60; i >= 0; i -= 4) b[(*n)++] = hx[(v >> i) & 15u];
}
static void fc_put(char *b, int *n, const char *p) { while (*p) b[(*n)++] = *p++; }
/* w: the host instruction word the fault was decoded from (translated code only, else NULL); the word at pc is read again
 * here, and a B in either says the site was backpatched (an alignment split stub) while the fault was in flight. */
static void fc_fail_w(const char *why, uint64_t pc, uint64_t addr, uint64_t rip, const uint32_t *w) {
    if (atomic_fetch_add_explicit(&g_fc_fail_logs, 1u, memory_order_relaxed) >= 32u) return;
    char b[288]; int n = 0;
    fc_put(b, &n, "[cpu_aot] fault_core unhandled: ");
    for (const char *p = why; *p && n < 120; ) b[n++] = *p++;
    fc_put(b, &n, " pc="); fc_hex(b, &n, pc);
    fc_put(b, &n, " a="); fc_hex(b, &n, addr);
    fc_put(b, &n, " rip="); fc_hex(b, &n, rip);
    if (w) {
        uint32_t now = __atomic_load_n((const uint32_t *)(uintptr_t)pc, __ATOMIC_ACQUIRE);
        fc_put(b, &n, " w="); fc_hex(b, &n, *w);
        fc_put(b, &n, " now="); fc_hex(b, &n, now);
        if ((*w & 0xFC000000u) == 0x14000000u || (now & 0xFC000000u) == 0x14000000u) fc_put(b, &n, " (B: backpatched)");
    }
    b[n++] = '\n';
    (void)!write(2, b, (size_t)n);
}
static void fc_fail(const char *why, uint64_t pc, uint64_t addr, uint64_t rip) { fc_fail_w(why, pc, addr, rip, NULL); }
static bool fault_core(fregs *r, bool align, uint64_t addr) {
    cpu_aot *a;
    slab *s = NULL;
    cpu_ctx *c = NULL;
    uint32_t *pc = (uint32_t *)(uintptr_t)r->pc;
    r->x[31] = 0;
    const uint64_t out = xnDirectLanding(r->pc);
    if (out) { r->pc = out; return true; }   /* a copy without locks: its caller takes the way with locks */
    pthread_mutex_lock(&g_list_mu);
    for (a = g_list; a; a = a->next) if ((s = slab_of(a, pc))) break;
    if (!a) for (c = g_ctx_list; c; c = c->next) if (atomic_load(&c->tid) == r->thread) { a = c->aot; break; }
    pthread_mutex_unlock(&g_list_mu); /* a and c stay valid: this thread is inside them */
    if (!a) return false;
    cpu_fault f; memset(&f, 0, sizeof f);
    uint64_t rip = 0;
    uint32_t w = 0, ud_prev = 0;
    bool tso_unaligned_access = false;
    if (s) {
        c = (cpu_ctx *)(uintptr_t)r->x[R_CTX];
        ud_prev = c->ud_n; c->ud_n = 0;   /* any other fault of this context ends a run of undecoded ones */
        w = __atomic_load_n(pc, __ATOMIC_ACQUIRE);
        if (align && backpatch(a, s, pc, r, &tso_unaligned_access)) return true;
        /* A data abort cannot come from a B: another thread's alignment fault backpatched this site (LDAR/STLR/LDAPUR/STLUR to
         * a B into a split stub) after this thread faulted on the old instruction. Run it again: the stub's plain access
         * faults again if it must, and that fault decodes (by hand needs the decoded access). */
        if (!align && (w & 0xFC000000u) == 0x14000000u) {
            pthread_mutex_lock(&a->pmu); a->st.fault_repatched++; pthread_mutex_unlock(&a->pmu);
            return true;
        }
        if (!map_find(a, pc, &rip)) { fc_fail("stub-pc(map_find)", r->pc, addr, 0); return false; } /* a stub: our own memory is broken */
    }
    if (align && s && !tso_unaligned_access) { /* a LOCK operation across 16 bytes */
        r->x[9] = CPU_ERR_MISALIGNED; r->x[10] = rip; r->x[11] = addr;
        r->pc = (uint64_t)(uintptr_t)a->slabs[0]->s_exit_err;
        return true;
    }
    mop m; memset(&m, 0, sizeof m);
    rep_ent rep; bool own = false, whole = false;   /* whole: pc is at the first access of a repair, m is all of the instruction it stands for */
    pthread_mutex_lock(&a->pmu);
    cpu_fault_cb cb = a->fault_cb; void *user = a->fault_user;
    pthread_mutex_unlock(&a->pmu);
    if (!cb || (align && !tso_unaligned_access)) { fc_fail(!cb ? "no-fault-cb" : "align-not-tso", r->pc, addr, rip); return false; }
    f.aot = a; f.ctx = c; f.host_pc = r->pc; f.fault_addr = f.addr = addr; f.thread = r->thread;
    if (s) {
        m = decode(w, r);
        if (pc >= s->slow_lo && out_of_line(a, s, pc, &rep, &own)) {
            /* One fault for the access, as if it were in one piece. Only the first access is taken for all of it: it is the one at the
             * instruction's address, and a load's plain one (the ordered loads after it read again; its register may be its base). */
            const mop o = decode(rep.orig, r);
            whole = m.kind == o.kind && m.ea == o.ea && (m.kind != MO_LD || w == rep.orig || (w & 0x3FE00C00u) == 0x38400000u);
            if (whole) m = o;
        }
        f.in_jit = true; f.can_raise = true; f.guest_rip = rip;
        if (m.kind) {
            f.addr = m.ea; f.bytes = m.bytes;
            f.access = m.kind == MO_LD || m.kind == MO_LDP ? CPU_ACCESS_R : m.kind == MO_ST || m.kind == MO_STP ? CPU_ACCESS_W : CPU_ACCESS_R | CPU_ACCESS_W;
        } else {
            f.undecoded = true;
            pthread_mutex_lock(&a->pmu); a->st.fault_undecoded++; pthread_mutex_unlock(&a->pmu);
            /* Livelock bound: the callback answers an undecoded fault with RETRY after a grant; a grant that cannot
             * help (a write to a unit downgraded to read) would fault here for ever. The 3rd in a row is fatal. */
            const uint64_t unit = addr >> 12;
            c->ud_n = c->ud_pc == r->pc && c->ud_unit == unit ? ud_prev + 1 : 1; c->ud_pc = r->pc; c->ud_unit = unit;
            if (c->ud_n >= 3) { c->ud_n = 0; fc_fail_w("undecoded-livelock(3 in a row at one pc and unit)", r->pc, addr, rip, &w); return false; }
        }
        for (int i = 0; i < 16; i++) f.gpr[i] = r->x[G2H[i]];
    } else {
        c->ud_n = 0; f.guest_rip = c->rip; f.can_raise = !c->host_busy; /* bytes and access stay 0: not marked undecoded, which is only for translated code */
        memcpy(f.gpr, c->gpr, sizeof f.gpr);
    }
    /* Count successful byte stores toward promotion as for emulation. */
    bool stored = s && try_byte_store(a, &m, r);
    if (stored) {
        writeback(r, &m);
        r->pc += 4;
        if (whole) r->pc = (uint64_t)(uintptr_t)(rep.site + 1);
    }
    switch (stored ? CPU_FAULT_BY_HAND : cb(user, &f)) {
    case CPU_FAULT_RETRY: return true;
    case CPU_FAULT_BY_HAND: {
        bool ok = stored || (s && m.kind && f.hand && emulate(r, &m, f.hand));
        if (ok && whole) r->pc = (uint64_t)(uintptr_t)(rep.site + 1);
        if (f.done) f.done(user, &f);
        if (ok && a->cfg.try_scalar && m.bytes <= (a->cfg.tso == CPU_TSO_HW ? 32u : 8u) && scalar_align_ok(&m)) {
            /* Include misses in a patched site's ordinary access tail.
             * Lost increments affect only the time to promotion. */
            _Atomic uint8_t *heat = scalar_heat(a, &m);
            uint8_t n = atomic_load_explicit(heat, memory_order_relaxed);
            if (n < (1u << SCALAR_HOT_SHIFT)) atomic_store_explicit(heat, n + 1, memory_order_relaxed);
        }
        /* The site to promote: pc itself, or the site an alignment split stub at pc stands for. An unaligned ordered access is
         * backpatched on its first alignment fault, and its plain LDUR / STUR would then fault through Mach for ever.
         * Its scalar stub ends in the same repair; unaligned plain accesses take the helper. */
        uint32_t *site = pc, sw = w, cur = w;
        if (ok && s && pc >= s->slow_lo) {
            site = a->cfg.try_scalar && whole && own && !rep.scalar ? rep.site : NULL;
            if (site) { sw = rep.orig; cur = __atomic_load_n(site, __ATOMIC_ACQUIRE); if ((cur & 0xFC000000u) != 0x14000000u) site = NULL; }
        }
        if (ok && site && site < s->slow_lo && scalar_site(a, sw, &m) &&
            (a->cfg.try_scalar || (a->cfg.try_store64 && m.kind == MO_ST && m.bytes == 8)))
            count_scalar_fault(a, c, s, site, cur, sw, &m, a->cfg.try_scalar ? 0 : f.addr >> 14);
        if (!ok) fc_fail_w(!s ? "by-hand-not-jit" : !m.kind ? "by-hand-undecoded" : !f.hand ? "by-hand-no-hand" : "by-hand-emulate-failed", r->pc, addr, rip, s ? &w : NULL);
        return ok;
    }
    case CPU_FAULT_TITLE:
        if (s) {
            r->x[9] = CPU_ERR_ACCESS; r->x[10] = rip; r->x[11] = addr;
            r->pc = (uint64_t)(uintptr_t)a->slabs[0]->s_exit_err;
            return true;
        }
        if (!f.can_raise) { fc_fail("title-fault-cannot-raise(host_busy)", r->pc, addr, f.guest_rip); return false; }
        c->status = CPU_ERR_ACCESS; c->err_rip = f.guest_rip; c->err_aux = addr;
        r->sp = c->host_sp; r->x[R_CTX] = (uint64_t)(uintptr_t)c; r->pc = (uint64_t)(uintptr_t)a->slabs[0]->s_abort;
        return true;
    default: fc_fail_w(f.undecoded && s ? "fault-cb-declined(undecoded)" : "fault-cb-declined", r->pc, addr, f.guest_rip, s ? &w : NULL); return false;
    }
}

/* driver: Mach thread state */
#define CODE_ALIGN 0x101 /* EXC_ARM_DA_ALIGN */
bool cpu_aot_fault(uint32_t thread, int64_t code, uint64_t addr) {
    arm_thread_state64_t ts;
    mach_msg_type_number_t n = ARM_THREAD_STATE64_COUNT;
    if (thread_get_state(thread, ARM_THREAD_STATE64, (thread_state_t)&ts, &n)) return false;
    fregs r; memset(&r, 0, offsetof(fregs, v)); r.have_v = r.put_v = false; r.uc = NULL; r.thread = thread;
    memcpy(r.x, ts.__x, sizeof ts.__x);
    r.x[29] = (uint64_t)ts.__fp; r.x[30] = (uint64_t)ts.__lr; r.sp = (uint64_t)ts.__sp; r.pc = (uint64_t)ts.__pc;
    if (!fault_core(&r, code == CODE_ALIGN, addr)) return false;
    memcpy(ts.__x, r.x, sizeof ts.__x);
    ts.__fp = r.x[29]; ts.__lr = r.x[30]; ts.__sp = r.sp; ts.__pc = r.pc;
    if (r.put_v) {
        arm_neon_state64_t ns; n = ARM_NEON_STATE64_COUNT;
        if (thread_get_state(thread, ARM_NEON_STATE64, (thread_state_t)&ns, &n)) return false;
        memcpy(ns.__v, r.v, sizeof r.v);
        if (thread_set_state(thread, ARM_NEON_STATE64, (thread_state_t)&ns, ARM_NEON_STATE64_COUNT)) return false;
    }
    return thread_set_state(thread, ARM_THREAD_STATE64, (thread_state_t)&ts, ARM_THREAD_STATE64_COUNT) == KERN_SUCCESS;
}

/* driver: Mach exception server (message layout of mach_exception_raise, public <mach/mach_exc.defs>) */
#pragma pack(push, 4)
typedef struct { mach_msg_header_t h; mach_msg_body_t body; mach_msg_port_descriptor_t thread, task; NDR_record_t ndr; exception_type_t exc; mach_msg_type_number_t ncode; int64_t code[2]; } exc_req;
typedef struct { exc_req q; uint8_t trailer[256]; } exc_buf;
typedef struct { mach_msg_header_t h; NDR_record_t ndr; kern_return_t rc; } exc_rep;
#pragma pack(pop)
static mach_port_t g_port;
static void *server(void *arg) {
    (void)arg;
    pthread_setname_np("cpu_aot.fault");
    for (;;) {
        exc_buf b;
        b.q.h.msgh_local_port = g_port; b.q.h.msgh_size = sizeof b;
        if (mach_msg(&b.q.h, MACH_RCV_MSG, 0, sizeof b, g_port, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL)) continue;
        if (b.q.h.msgh_id != 2405) { mach_msg_destroy(&b.q.h); continue; }
        const uint64_t wt = xnWtOn() ? clock_gettime_nsec_np(CLOCK_UPTIME_RAW) : 0;   /* wake trace: the thread is stopped meanwhile */
        bool mine = b.q.task.name == mach_task_self() && b.q.exc == EXC_BAD_ACCESS && b.q.ncode == 2 && cpu_aot_fault(b.q.thread.name, b.q.code[0], (uint64_t)b.q.code[1]);
        if (wt) xnWtMark(XN_WT_FAULT, (uint64_t)b.q.code[1], b.q.thread.name, wt, clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
        /* Not ours: failure makes the kernel go on to the host port and then BSD signals. Exception ports are immovable, so the message
         * itself cannot be handed to a previous server; an embedder that has one uses CPU_FAULT_EMBEDDER and cpu_aot_fault(). */
        exc_rep rep; memset(&rep, 0, sizeof rep);
        rep.h.msgh_bits = MACH_MSGH_BITS(MACH_MSGH_BITS_REMOTE(b.q.h.msgh_bits), 0);
        rep.h.msgh_remote_port = b.q.h.msgh_remote_port; rep.h.msgh_size = sizeof rep; rep.h.msgh_id = b.q.h.msgh_id + 100;
        rep.ndr = NDR_record; rep.rc = mine ? KERN_SUCCESS : KERN_FAILURE;
        mach_msg(&rep.h, MACH_SEND_MSG, sizeof rep, 0, MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
        mach_port_deallocate(mach_task_self(), b.q.thread.name);
        mach_port_deallocate(mach_task_self(), b.q.task.name);
    }
    return NULL;
}
static bool mach_up(void) {
    mach_port_t self = mach_task_self();
    if (mach_port_allocate(self, MACH_PORT_RIGHT_RECEIVE, &g_port)) return false;
    if (mach_port_insert_right(self, g_port, g_port, MACH_MSG_TYPE_MAKE_SEND)) return false;
    for (int i = 0; i < CPU_FAULT_SERVERS; i++) { /* all receive on the one port: a callback that blocks does not stop the others */
        pthread_t t;
        if (pthread_create(&t, NULL, server, NULL)) { if (i) break; return false; }
        pthread_detach(t);
    }
    return task_set_exception_ports(self, EXC_MASK_BAD_ACCESS, g_port, (exception_behavior_t)(EXCEPTION_DEFAULT | MACH_EXCEPTION_CODES), THREAD_STATE_NONE) == KERN_SUCCESS;
}

/* driver: signals (fallback)
 * The fault is synchronous and the faulting thread is in translated code or a leaf helper, so it holds none of our locks. */
static struct sigaction g_old[2];
static void on_sig(int sig, siginfo_t *si, void *uc_) {
    ucontext_t *uc = uc_;
    fregs r; memset(&r, 0, offsetof(fregs, v)); r.have_v = r.put_v = false; r.uc = uc; r.thread = pthread_mach_thread_np(pthread_self());
    memcpy(r.x, uc->uc_mcontext->__ss.__x, sizeof uc->uc_mcontext->__ss.__x);
    r.x[29] = (uint64_t)uc->uc_mcontext->__ss.__fp; r.x[30] = (uint64_t)uc->uc_mcontext->__ss.__lr;
    r.sp = (uint64_t)uc->uc_mcontext->__ss.__sp; r.pc = (uint64_t)uc->uc_mcontext->__ss.__pc;
    bool align = (uc->uc_mcontext->__es.__esr & 0x3f) == 0x21; /* DFSC: alignment */
    if (fault_core(&r, align, (uint64_t)uc->uc_mcontext->__es.__far)) {
        memcpy(uc->uc_mcontext->__ss.__x, r.x, sizeof uc->uc_mcontext->__ss.__x);
        uc->uc_mcontext->__ss.__fp = r.x[29]; uc->uc_mcontext->__ss.__lr = r.x[30]; uc->uc_mcontext->__ss.__sp = r.sp; uc->uc_mcontext->__ss.__pc = r.pc;
        if (r.put_v) memcpy(uc->uc_mcontext->__ns.__v, r.v, sizeof r.v);
        return;
    }
    struct sigaction *o = &g_old[sig == SIGSEGV];
    if (o->sa_handler != SIG_DFL && o->sa_handler != SIG_IGN) { /* tested first: exec resets a handler to SIG_DFL but leaves SA_SIGINFO set */
        if (o->sa_flags & SA_SIGINFO) o->sa_sigaction(sig, si, uc_); else o->sa_handler(sig);
        return;
    }
    signal(sig, SIG_DFL);
}
static int g_active = -1;
void fault_install(cpu_fault_mode m) {
    if (g_active >= 0) return;
    if (m == CPU_FAULT_MACH && !mach_up()) m = CPU_FAULT_SIGNAL;
    if (m == CPU_FAULT_SIGNAL) {
        struct sigaction sa; memset(&sa, 0, sizeof sa);
        sa.sa_sigaction = on_sig; sa.sa_flags = SA_SIGINFO;
        sigaction(SIGBUS, &sa, &g_old[0]); sigaction(SIGSEGV, &sa, &g_old[1]);
    }
    g_active = (int)m;
}
cpu_fault_mode cpu_aot_fault_mode_active(void) { pthread_mutex_lock(&g_list_mu); int m = g_active; pthread_mutex_unlock(&g_list_mu); return m < 0 ? CPU_FAULT_EMBEDDER : (cpu_fault_mode)m; }
