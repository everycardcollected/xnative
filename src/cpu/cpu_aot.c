/* Runtime: code cache, entry/exit stubs, dispatch, chaining, thunks, helpers, split-access fault handling. */
#define _DARWIN_C_SOURCE
#include "aot_int.h"
#include <arm_neon.h>
#include <dlfcn.h>
#include <libkern/OSCacheControl.h>
#include <mach/mach_time.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define SHADOW_TOP 0x20000u

pthread_mutex_t g_list_mu = PTHREAD_MUTEX_INITIALIZER; /* holders never touch memory that can fault: the fault server takes it */
cpu_aot *g_list;
cpu_ctx *g_ctx_list;

const char *cpu_status_name(cpu_status s) {
    static const char *const n[] = { "CPU_OK", "CPU_ERR_UNKNOWN_OP", "CPU_ERR_TRUNCATED", "CPU_ERR_BAD_LOCK", "CPU_ERR_JIT_FULL", "CPU_ERR_MISALIGNED",
        "CPU_ERR_DIVIDE", "CPU_ERR_BAD_RIP", "CPU_ERR_TRAP", "CPU_ERR_PRIV", "CPU_ERR_NOMEM", "CPU_ERR_INTERNAL", "CPU_ERR_ACCESS", "CPU_ERR_ORDER" };
    return (unsigned)s < sizeof n / sizeof n[0] ? n[s] : "?";
}

/* block hash (lock-free readers, single writer under mu) */
static size_t hh(uint64_t r, size_t cap) { return (size_t)((r * 0x9E3779B97F4A7C15ull) >> 32) & (cap - 1); }
static uint32_t *ht_find_lockfree(const cpu_aot *a, uint64_t rip) {
    const ht_tbl *t = atomic_load_explicit(&a->ht_cur, memory_order_acquire);
    if (!t) return NULL;
    size_t mask = t->cap - 1;
    for (size_t h = hh(rip, t->cap);; h = (h + 1) & mask) {
        uint32_t *host = __atomic_load_n(&t->ent[h].host, __ATOMIC_ACQUIRE);
        if (!host) return NULL;
        if (t->ent[h].rip == rip) return host;
    }
}
blk_ent *ht_find(cpu_aot *a, uint64_t rip) {
    ht_tbl *t = atomic_load_explicit(&a->ht_cur, memory_order_relaxed);
    if (!t) return NULL;
    for (size_t h = hh(rip, t->cap); t->ent[h].host; h = (h + 1) & (t->cap - 1)) if (t->ent[h].rip == rip) return &t->ent[h];
    return NULL;
}
bool ht_put(cpu_aot *a, uint64_t rip, uint32_t *host, uint8_t fl, uint16_t hi) {
    ht_tbl *t = atomic_load_explicit(&a->ht_cur, memory_order_relaxed);
    size_t cap = t ? t->cap : 0;
    if ((a->ht_n + 1) * 10 > cap * 6) {
        size_t nc = cap ? cap * 2 : 1 << 14;
        ht_tbl *n = calloc(1, sizeof *n + nc * sizeof(blk_ent));
        if (!n) return false;
        n->cap = nc;
        if (t) {
            for (size_t i = 0; i < t->cap; i++) if (t->ent[i].host) {
                size_t h = hh(t->ent[i].rip, nc);
                while (n->ent[h].host) h = (h + 1) & (nc - 1);
                n->ent[h] = t->ent[i];
            }
            t->prev = a->ht_retired;
            a->ht_retired = t;
        }
        atomic_store_explicit(&a->ht_cur, n, memory_order_release);
        t = n;
    }
    blk_ent *e = ht_find(a, rip);
    if (e) {
        e->hi_live = hi; e->fl_live = fl;
        __atomic_store_n(&e->host, host, __ATOMIC_RELEASE);
        return true;
    }
    size_t h = hh(rip, t->cap);
    while (t->ent[h].host) h = (h + 1) & (t->cap - 1);
    t->ent[h].rip = rip; t->ent[h].hi_live = hi; t->ent[h].fl_live = fl;
    __atomic_store_n(&t->ent[h].host, host, __ATOMIC_RELEASE);
    a->ht_n++;
    return true;
}
const code_range *range_of(const cpu_aot *a, uint64_t rip) {
    if (a->ranges_overlap) { /* first registered wins */
        for (size_t i = 0; i < a->nranges; i++) if (rip >= a->ranges[i].lo && rip < a->ranges[i].hi) return &a->ranges[i];
        return NULL;
    }
    size_t lo = 0, hi = a->nranges;
    while (lo < hi) { size_t m = (lo + hi) / 2; if (a->ranges[m].lo <= rip) lo = m + 1; else hi = m; }
    return lo && rip < a->ranges[lo - 1].hi ? &a->ranges[lo - 1] : NULL;
}
bool ro_contains(const cpu_aot *a, uint64_t at, uint64_t n) {
    size_t lo = 0, hi = a->nro;
    while (lo < hi) { size_t m = (lo + hi) / 2; if (a->ro[m].lo <= at) lo = m + 1; else hi = m; }
    return lo && at + n <= a->ro[lo - 1].hi && at + n >= at;
}

/* compile / patch */
static uint64_t now_ns(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
static cpu_status ensure(cpu_aot *a, uint64_t rip, uint32_t **host, cpu_error *err) { /* mu held */
    blk_ent *e = ht_find(a, rip);
    if (!e) {
        uint64_t t0 = now_ns();
        jit_write(true);
        cpu_status s = region_compile(a->comp, rip, err);
        jit_write(false);
        a->st.compile_ns += now_ns() - t0;
        if (s) return s;
        e = ht_find(a, rip);
    }
    *host = e->host;
    return CPU_OK;
}
/* B / BL / NOP site; single-word, concurrently modifiable per the Arm ARM. pmu held, JIT writable. False: no veneer space. */
static bool patch_branch(cpu_aot *a, uint32_t *site, const uint32_t *to) {
    const uint32_t *r = reach(a, site, to);
    if (!r) return false;
    if (r != to) a->st.cross_slab++;
    uint32_t w = *site, bl = (w & 0xFC000000u) == 0x94000000u ? 0x94000000u : 0x14000000u;
    __atomic_store_n(site, bl | ((uint32_t)(r - site) & 0x3ffffff), __ATOMIC_RELEASE);
    sys_icache_invalidate(site, 4);
    return true;
}
static const void *rt_dispatch(cpu_ctx *c, uint64_t rip) {
    cpu_aot *a = c->aot;
    /* Single-writer per-context counter (no cross-core RMW contention); folded in cpu_aot_stats / cpu_ctx_destroy. */
    atomic_store_explicit(&c->dispatches, atomic_load_explicit(&c->dispatches, memory_order_relaxed) + 1, memory_order_relaxed);
    uint32_t *h = ht_find_lockfree(a, rip);
    if (__builtin_expect(!h, 0)) {
        c->host_busy++; /* holds mu: a fault in here must not cut the frame off */
        pthread_mutex_lock(&a->mu);
        cpu_status s = ensure(a, rip, &h, &c->err);
        pthread_mutex_unlock(&a->mu);
        c->host_busy--;
        if (s) { c->status = s; c->err_rip = c->err.rip; c->err_aux = 0; return NULL; }
    }
    jc_ent *j = &((jc_ent *)(uintptr_t)c->jcache)[jc_hash(rip, JC_BITS_DEFAULT)];
    j->rip = rip; j->host = h;
    return h;
}
static const void *rt_link(cpu_ctx *c, uint64_t rip, uint32_t *site) {
    cpu_aot *a = c->aot;
    uint32_t *h = NULL;
    c->host_busy++;
    pthread_mutex_lock(&a->mu);
    cpu_status s = ensure(a, rip, &h, &c->err);
    if (!s) {
        pthread_mutex_lock(&a->pmu);
        jit_write(true);
        if (patch_branch(a, site, h)) a->st.chained++;
        jit_write(false);
        pthread_mutex_unlock(&a->pmu);
    }
    pthread_mutex_unlock(&a->mu);
    c->host_busy--;
    if (s) { c->status = s; c->err_rip = c->err.rip; c->err_aux = 0; return NULL; }
    return h;
}
/* stubs */
#define E(w) em(&s, (w))
static asmb s; /* stub assembly, under stub_mu */
static void ldx(int t, int off, bool load) { a_ldst(&s, 8, load, t, R_CTX, off, 17); }
_Static_assert(CTX(gpr) < 4096 && CTX(pf) == CTX(nzcv) + 8 && CTX(nzcv) - CTX(gpr) <= 504 - 8, "cpu_ctx STP layout");
static void state_gpr(bool load) {
    a_addsub_imm(&s, 1, false, false, 14, R_CTX, (uint32_t)CTX(gpr));
    for (int g = 0; g < 16; g += 2) {
        E((load ? 0xA9400000u : 0xA9000000u) | (uint32_t)g << 15 | (uint32_t)G2H[g + 1] << 10 | 14u << 5 | (uint32_t)G2H[g]);
    }
}
static void state(bool load) {
    state_gpr(load);
    for (int i = 0; i < VT0; i += 2) E((load ? 0xAD400000u : 0xAD000000u) | (uint32_t)i << 15 | (uint32_t)(i + 1) << 10 | (uint32_t)R_CTX << 5 | (uint32_t)i);
    uint32_t nf_imm = (uint32_t)((CTX(nzcv) - CTX(gpr)) / 8);
    if (load) {
        E(0xA9400000u | nf_imm << 15 | (uint32_t)R_PF << 10 | 14u << 5 | 9u); /* ldp x9, x7, [x14, #nzcv-gpr] */
        E(A_MSR_NZCV(9));
    } else {
        E(A_MRS_NZCV(12));
        E(0xA9000000u | nf_imm << 15 | (uint32_t)R_PF << 10 | 14u << 5 | 12u); /* stp x12, x7, [x14, #nzcv-gpr] */
    }
    ldx(R_SHADOW, CTX(shadow), load);
}
static void fpcr(bool guest) { ldx(12, guest ? CTX(fpcr_guest) : CTX(fpcr_host), true); E(A_MSR_FPCR(12)); }
static void sub_sp(int n, bool sub) { E((sub ? 0xD10003FFu : 0x910003FFu) | (uint32_t)n << 10); }
static void callee(bool load) {
    for (int i = 0; i < 6; i++) E((load ? 0xA9400000u : 0xA9000000u) | (uint32_t)(2 * i) << 15 | (uint32_t)(20 + 2 * i) << 10 | 31u << 5 | (uint32_t)(19 + 2 * i));
    for (int i = 0; i < 4; i++) E((load ? 0x6D400000u : 0x6D000000u) | (uint32_t)(12 + 2 * i) << 15 | (uint32_t)(9 + 2 * i) << 10 | 31u << 5 | (uint32_t)(8 + 2 * i));
}
static void emit_leave(void) { state(false); fpcr(false); callee(true); sub_sp(160, false); E(A_RET(30)); }
static void call_c(const void *fn) {
    a_movi(&s, 16, (uint64_t)(uintptr_t)fn); E(A_BLR(16));
}
static pthread_mutex_t stub_mu = PTHREAD_MUTEX_INITIALIZER;
void build_stubs(cpu_aot *a, slab *sl) {
    pthread_mutex_lock(&stub_mu);
    s = (asmb){ sl->base, sl->base, sl->limit, false };
    /* enter(ctx, host): AAPCS64 callable */
    if (!a->enter) a->enter = (void (*)(cpu_ctx *, const void *))(uintptr_t)s.p;
    sub_sp(160, true); callee(false);
    a_mov(&s, 1, R_CTX, 0);
    a_mov(&s, 1, 16, 1);
    a_mov_sp(&s, 12, 31); ldx(12, CTX(host_sp), false);
    E(A_MRS_FPCR(12)); ldx(12, CTX(fpcr_host), false);
    fpcr(true); state(true);
    E(A_BR(16));
    /* normal return to host */
    sl->s_exit_ok = s.p; ldx(31, CTX(status), false); emit_leave();
    /* fault: x9 status, x10 rip, x11 aux */
    sl->s_exit_err = s.p; ldx(9, CTX(status), false); ldx(10, CTX(err_rip), false); ldx(11, CTX(err_aux), false); emit_leave();
    /* a leaf helper faulted: x28 = ctx and sp = host_sp set by the fault handler, guest state already in the context */
    sl->s_abort = s.p; fpcr(false); callee(true); sub_sp(160, false); E(A_RET(30));
    /* dispatch: x9 = guest target */
    sl->s_dispatch = s.p;
    ldx(12, CTX(jcache), true);
    a_rrr_sh(&s, I_EOR, 1, 13, 9, 9, SH_LSR, 4);
    a_rrr_sh(&s, I_EOR, 1, 13, 13, 9, SH_LSR, 18);
    a_bfm(&s, 1, 0x53000000u, 13, 13, 60, JC_BITS_DEFAULT - 1);
    a_rrr(&s, I_ADD, 1, 12, 12, 13);
    E(0xA9400000u | 15u << 10 | 12u << 5 | 14u);
    a_rrr(&s, I_SUB, 1, 14, 14, 9);
    a_cbz(&s, 1, true, 14, 2); E(A_BR(15));
    /* dispatch_miss: caller already probed jcache and missed; x9 = guest target */
    sl->s_dispatch_miss = s.p;
    ldx(9, CTX(rip), false);
    state(false); fpcr(false);
    a_mov(&s, 1, 0, R_CTX); ldx(1, CTX(rip), true);
    call_c((const void *)rt_dispatch);
    uint32_t *fail = s.p; a_cbz(&s, 1, false, 0, 0);
    uint32_t *resume = s.p;
    a_mov(&s, 1, 16, 0); fpcr(true); state(true); E(A_BR(16));
    *fail |= ((uint32_t)(s.p - fail) & 0x7ffff) << 5;
    callee(true); sub_sp(160, false); E(A_RET(30)); /* state already saved, host FPCR restored */
    /* link: x9 = guest target, x10 = patch site */
    sl->s_link = s.p;
    ldx(9, CTX(rip), false); a_mov(&s, 1, 17, 10); ldx(10, CTX(ea), false);
    state(false); fpcr(false);
    a_mov(&s, 1, 0, R_CTX); ldx(1, CTX(rip), true); ldx(2, CTX(ea), true);
    call_c((const void *)rt_link);
    a_cbz(&s, 1, true, 0, (int)(resume - s.p));
    callee(true); sub_sp(160, false); E(A_RET(30));
    /* spill: x16 = fn(ctx, x10), x11 = guest rip; returns status in x9 */
    sl->s_spill = s.p;
    ldx(11, CTX(rip), false);
    state(false); fpcr(false);
    a_mov(&s, 1, 19, 30);
    a_mov(&s, 1, 0, R_CTX); a_mov(&s, 1, 1, 10);
    E(A_BLR(16));
    a_mov(&s, 1, 30, 19); a_mov(&s, 0, 17, 0);
    fpcr(true); state(true);
    a_mov(&s, 1, 9, 17);
    E(A_RET(30));
    /* thunk: x16 = fn(ctx, x10), x11 = guest rip (Win64/vectorcall ABI: saves GPRs, XMM0..15, YMM0..5 hi, NZCV, PF, shadow; skips YMM6..9 hi and rt_user wrapper) */
    sl->s_thunk = s.p;
    ldx(11, CTX(rip), false);
    state_gpr(false);
    for (int i = 0; i < 22; i += 2) E(0xAD000000u | (uint32_t)i << 15 | (uint32_t)(i + 1) << 10 | (uint32_t)R_CTX << 5 | (uint32_t)i);
    {
        uint32_t nf_imm = (uint32_t)((CTX(nzcv) - CTX(gpr)) / 8);
        E(A_MRS_NZCV(12));
        E(0xA9000000u | nf_imm << 15 | (uint32_t)R_PF << 10 | 14u << 5 | 12u); /* stp x12, x7, [x14, #nzcv-gpr] */
    }
    ldx(R_SHADOW, CTX(shadow), false);
    fpcr(false);
    a_ldst(&s, 4, true, 12, R_CTX, CTX(host_busy), 17);
    a_addsub_imm(&s, 0, false, false, 12, 12, 1);
    a_ldst(&s, 4, false, 12, R_CTX, CTX(host_busy), 17);
    a_mov(&s, 1, 19, 30);
    a_mov(&s, 1, 0, R_CTX); a_mov(&s, 1, 1, 10);
    /* HW: the game's stores before a call come before what our function loads with acquire (is an event set?), and our stores before what
     * the game loads after it. Ordered accesses (STLUR, LDAR) do that by themselves, plain ones wait behind a store-release and a
     * load-acquire, cheaper than a DMB: STLUR xzr, [sp, #-8]; LDAR x17, [sp]. */
    const bool pair = a->cfg.tso == CPU_TSO_HW;
    if (pair) { E(0xD9000000u | (0x1ffu & (uint32_t)-8) << 12 | 31u << 5 | 31u); E(0xC8DFFC00u | 31u << 5 | 17u); }
    E(A_BLR(16));
    if (pair) { E(0xD9000000u | (0x1ffu & (uint32_t)-8) << 12 | 31u << 5 | 31u); E(0xC8DFFC00u | 31u << 5 | 17u); }
    a_mov(&s, 1, 30, 19);
    a_ldst(&s, 4, true, 12, R_CTX, CTX(host_busy), 17);
    a_addsub_imm(&s, 0, true, false, 12, 12, 1);
    a_ldst(&s, 4, false, 12, R_CTX, CTX(host_busy), 17);
    fpcr(true);
    for (int i = 0; i < 22; i += 2) E(0xAD400000u | (uint32_t)i << 15 | (uint32_t)(i + 1) << 10 | (uint32_t)R_CTX << 5 | (uint32_t)i);
    ldx(R_SHADOW, CTX(shadow), true);
    state_gpr(true);
    {
        uint32_t nf_imm = (uint32_t)((CTX(nzcv) - CTX(gpr)) / 8);
        E(0xA9400000u | nf_imm << 15 | (uint32_t)R_PF << 10 | 14u << 5 | 9u);  /* ldp x9, x7, [x14, #nzcv-gpr] */
        E(A_MSR_NZCV(9));
    }
    E(A_RET(30));
    sl->cur = sl->stubs_end = s.p;
    pthread_mutex_unlock(&stub_mu);
}

/* The processor's own x86 order.
 * It belongs to the thread, is off in a new one whoever made it, and stays through system calls, signals and a fault server's edits of the
 * thread's state (measured 2026-12-25, runs/research/second-opinions/x86-order/RESULT.md). So the mark is the thread's, not a cpu_ctx's:
 * a pool worker makes many of those. */
static int (*_Atomic g_order_set)(int);
static _Atomic unsigned g_order_threads;
static _Thread_local bool tl_order;
static int order_set(int on) {
    int (*f)(int) = atomic_load(&g_order_set);
    if (!f) {
        void *p = dlsym(RTLD_DEFAULT, "thread_set_x86_64_compat");
        if (!p) return -1;
        memcpy(&f, &p, sizeof f);
        int (*none)(int) = NULL;
        atomic_compare_exchange_strong(&g_order_set, &none, f);
    }
    return f(on);
}
bool cpu_order_ask(void) {
    if (__builtin_expect(tl_order, 1)) return true;
    if (order_set(1)) return false;
    atomic_fetch_add(&g_order_threads, 1);
    return tl_order = true;
}
bool cpu_order_available(void) { return tl_order || (!order_set(1) && !order_set(0)); }
unsigned cpu_order_threads(void) { return atomic_load(&g_order_threads); }
void cpu_order_test(int (*set)(int)) { atomic_store(&g_order_set, set); }

/* lifecycle */
static cpu_status fail(cpu_error *err, cpu_status st, const char *m) {
    if (err) { memset(err, 0, sizeof *err); err->status = st; snprintf(err->msg, sizeof err->msg, "%s", m); }
    return st;
}
cpu_aot *cpu_aot_create(const cpu_config *cfg, cpu_error *err) {
    if (cfg && (cfg->tso == CPU_TSO_HW || cfg->ask_order)) {
        if (!cpu_order_available()) { fail(err, CPU_ERR_ORDER, "the system refuses this program the processor's x86 order"); return NULL; }
    }
    cpu_aot *a = calloc(1, sizeof *a);
    if (!a) { fail(err, CPU_ERR_NOMEM, "calloc"); return NULL; }
    if (cfg) a->cfg = *cfg;
    cpu_config *f = &a->cfg;
    if (!f->cache_size) f->cache_size = 64u << 20;
    if (f->cache_size < 65536) f->cache_size = 65536;
    f->cache_size = (f->cache_size + 16383) & ~(size_t)16383;
    if (!f->slab_size) f->slab_size = 96u << 20;
    if (f->slab_size > (120u << 20)) f->slab_size = 120u << 20;
    if (f->slab_size < 65536) f->slab_size = 65536;
    f->slab_size = (f->slab_size + 16383) & ~(size_t)16383;
    if (f->cache_size / f->slab_size >= MAX_SLABS) {
        free(a); fail(err, CPU_ERR_INTERNAL, "bad code memory configuration"); return NULL;
    }
    {
        uint64_t cntfrq = 0;
        __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(cntfrq));
        a->rdtsc_mode = 0;
        if (cntfrq == 1000000000ull) a->rdtsc_mode = 1;
        else if (cntfrq == 24000000ull) a->rdtsc_mode = 2;
    }
    { const char *e = getenv("XNATIVE_PIECE_TAIL"); a->piece_tail = e && atoi(e) == 1; }
    a->comp = calloc(1, sizeof *a->comp);
    pthread_mutex_init(&a->mu, NULL);
    pthread_mutex_init(&a->pmu, NULL);
    slab *s0 = NULL;
    if (a->comp) { a->comp->a = a; jit_write(true); s0 = slab_new(a); jit_write(false); }
    if (!s0) { free(a->comp); free(a); fail(err, CPU_ERR_NOMEM, "code memory mmap failed (or MAP_JIT forbidden in this process)"); return NULL; }
    ht_put(a, MAGIC_RET, s0->s_exit_ok, 0, 0);
    pthread_mutex_lock(&g_list_mu);
    a->next = g_list; g_list = a;
    fault_install(f->fault_mode);
    pthread_mutex_unlock(&g_list_mu);
    if (err) memset(err, 0, sizeof *err);
    return a;
}
void cpu_aot_destroy(cpu_aot *a) {
    if (!a) return;
    pthread_mutex_lock(&g_list_mu);
    for (cpu_aot **h = &g_list; *h; h = &(*h)->next) if (*h == a) { *h = a->next; break; }
    pthread_mutex_unlock(&g_list_mu);
    for (unsigned i = 0; i < a->nslabs; i++) {
        slab *s = a->slabs[i];
        munmap(s->base, s->len);
        free(s->reg); free(s->rep); free(s->vh); free(s);
    }
    for (blob *b = a->blobs, *n; b; b = n) { n = b->next; free(b); }
    comp *c = a->comp;
    free(c->in); free(c->elide); free(c->fl_after); free(c->hi_after); free(c->order); free(c->b); free(c->rmap); free(c->work);
    free(c->fx); free(c->cx); free(c->ex); free(c->lit); free(c->pm); free(c);
    for (size_t i = 0; i < a->nthunks; i++) free(a->thunks[i]);
    free(a->thunks); free(a->ranges); free(a->ro);
    for (ht_tbl *t = a->ht_retired, *n; t; t = n) { n = t->prev; free(t); }
    free(atomic_load_explicit(&a->ht_cur, memory_order_relaxed));
    free(a->pend);
    pthread_mutex_destroy(&a->mu); pthread_mutex_destroy(&a->pmu);
    free(a);
}
static bool grow(void **p, size_t *cap, size_t n, size_t esz) { /* make room for one more */
    if (n < *cap) return true;
    size_t nc = *cap ? *cap * 2 : 64;
    void *q = realloc(*p, nc * esz);
    if (!q) return false;
    *p = q; *cap = nc;
    return true;
}
cpu_status cpu_aot_add_code(cpu_aot *a, uint64_t base, size_t size, uint64_t image_base, const uint32_t *pd, size_t np) {
    if (!size || base + size < base) return CPU_ERR_INTERNAL;
    cpu_status st = CPU_ERR_NOMEM;
    pthread_mutex_lock(&a->mu);
    if (grow((void **)&a->ranges, &a->cap_ranges, a->nranges, sizeof *a->ranges)) {
        code_range r = { base, base + size, image_base, pd, np };
        for (size_t i = 0; i < a->nranges; i++) if (r.lo < a->ranges[i].hi && a->ranges[i].lo < r.hi) a->ranges_overlap = true;
        size_t i = a->nranges++;
        if (!a->ranges_overlap) for (; i && a->ranges[i - 1].lo > base; i--) a->ranges[i] = a->ranges[i - 1]; /* sorted */
        a->ranges[i] = r;
        st = CPU_OK;
    }
    pthread_mutex_unlock(&a->mu);
    return st;
}
cpu_status cpu_aot_add_rodata(cpu_aot *a, uint64_t base, size_t size) {
    if (!size || base + size < base) return CPU_ERR_INTERNAL;
    cpu_status st = CPU_ERR_NOMEM;
    pthread_mutex_lock(&a->mu);
    if (grow((void **)&a->ro, &a->cap_ro, a->nro, sizeof *a->ro)) {
        size_t i = a->nro++, k = 0;
        for (; i && a->ro[i - 1].lo > base; i--) a->ro[i] = a->ro[i - 1];
        a->ro[i].lo = base; a->ro[i].hi = base + size;
        for (i = 1; i < a->nro; i++) { /* sorted, disjoint */
            if (a->ro[i].lo <= a->ro[k].hi) { if (a->ro[i].hi > a->ro[k].hi) a->ro[k].hi = a->ro[i].hi; } else a->ro[++k] = a->ro[i];
        }
        a->nro = k + 1;
        st = CPU_OK;
    }
    pthread_mutex_unlock(&a->mu);
    return st;
}
cpu_status cpu_aot_compile(cpu_aot *a, uint64_t rip, cpu_error *err) {
    uint32_t *h;
    pthread_mutex_lock(&a->mu);
    cpu_status st = ensure(a, rip, &h, err);
    pthread_mutex_unlock(&a->mu);
    return st;
}
size_t cpu_aot_link(cpu_aot *a) {
    size_t n = 0, k = 0;
    pthread_mutex_lock(&a->mu);
    pthread_mutex_lock(&a->pmu);
    jit_write(true);
    for (size_t i = 0; i < a->npend; i++) {
        blk_ent *e = ht_find(a, a->pend[i].rip);
        if (e && patch_branch(a, a->pend[i].site, e->host)) n++; else a->pend[k++] = a->pend[i];
    }
    a->npend = k; a->st.chained += n;
    jit_write(false);
    pthread_mutex_unlock(&a->pmu);
    pthread_mutex_unlock(&a->mu);
    return n;
}
void cpu_aot_stats(const cpu_aot *a, cpu_stats *o) {
    *o = a->st;
    pthread_mutex_lock(&g_list_mu);
    uint64_t d = a->st.dispatches;
    for (cpu_ctx *c = g_ctx_list; c; c = c->next)
        if (c->aot == a) d += atomic_load_explicit(&c->dispatches, memory_order_relaxed);
    pthread_mutex_unlock(&g_list_mu);
    o->dispatches = d;
    o->thunks = a->nthunks;
    o->piece_tail = a->piece_tail;
}
void cpu_aot_set_fault_cb(cpu_aot *a, cpu_fault_cb cb, void *user) { pthread_mutex_lock(&a->pmu); a->fault_cb = cb; a->fault_user = user; pthread_mutex_unlock(&a->pmu); }

/* The same pair as in s_thunk, for the ways that do not pass it (no_abi). */
static inline void order_out(const cpu_ctx *c) {
    if (c->aot->cfg.tso != CPU_TSO_HW) return;
    uint64_t t = 0, u;
    __asm__ volatile("stlr %1, [%2]\n ldar %0, [%2]" : "=&r"(u) : "r"(t), "r"(&t) : "memory");
}
/* thunks */
static cpu_status rt_user(cpu_ctx *c, uint64_t t_) { const thunk *t = (const thunk *)(uintptr_t)t_; order_out(c); c->host_busy++; t->fn2(c, t->user); c->host_busy--; order_out(c); return CPU_OK; }
static cpu_status rt_leaf(cpu_ctx *c, uint64_t t_) { /* no_abi fallback for leaf fast thunks */
    const thunk *th = (const thunk *)(uintptr_t)t_;
    switch (th->kind) {
    case CPU_THUNK_F1: {
        float a = 0.0f; memcpy(&a, c->v[0], 4);
        float r = th->leaf.f1(a);
        memset(c->v[0], 0, 16); memcpy(c->v[0], &r, 4);
        return CPU_OK;
    }
    case CPU_THUNK_F2: {
        float a = 0.0f, b = 0.0f; memcpy(&a, c->v[0], 4); memcpy(&b, c->v[1], 4);
        float r = th->leaf.f2(a, b);
        memset(c->v[0], 0, 16); memcpy(c->v[0], &r, 4);
        return CPU_OK;
    }
    case CPU_THUNK_D1: {
        double a = 0.0; memcpy(&a, c->v[0], 8);
        double r = th->leaf.d1(a);
        memset(c->v[0], 0, 16); memcpy(c->v[0], &r, 8);
        return CPU_OK;
    }
    case CPU_THUNK_D2: {
        double a = 0.0, b = 0.0; memcpy(&a, c->v[0], 8); memcpy(&b, c->v[1], 8);
        double r = th->leaf.d2(a, b);
        memset(c->v[0], 0, 16); memcpy(c->v[0], &r, 8);
        return CPU_OK;
    }
    case CPU_THUNK_FAST3:
        c->host_busy++;
        c->gpr[CPU_RAX] = th->leaf.fast3(c->gpr[CPU_RCX], c->gpr[CPU_RDX], c->gpr[CPU_R8], th->user, c);
        c->host_busy--;
        return CPU_OK;
    default:
        return CPU_ERR_INTERNAL;
    }
}
static bool is_math_thunk(cpu_thunk_kind k) {
    return k == CPU_THUNK_F1 || k == CPU_THUNK_F2 || k == CPU_THUNK_D1 || k == CPU_THUNK_D2;
}
static bool emit_thunk_at(cpu_aot *a, const thunk *th) {
    slab *sl = a->cs;
    asmb t = { sl->cur, sl->cur, sl->limit, false };
    uint64_t rip = th->rip;
    if (th->kind == CPU_THUNK_GENERIC && !a->cfg.no_abi) {
        a_movi(&t, 16, (uint64_t)(uintptr_t)th->fn2);
        a_movi(&t, 10, (uint64_t)(uintptr_t)th->user);
        a_movi(&t, 11, rip);
        em(&t, 0x94000000u | ((uint32_t)(a->s_thunk - t.p) & 0x3ffffff));
    } else if (is_math_thunk(th->kind) && !a->cfg.no_abi) {
        /* Direct ARM64 leaf FP math thunk: XMM0(,XMM1) are already in V0(,V1); Win64 nonvolatile GPRs + RSP + CTX +
         * SHADOW are AAPCS64 callee-saved (x19..x29). Save/restore XMM6..XMM15 (Q6..Q15), switch to host FPCR for
         * libm, zero V0 upper bits under host FPCR (NEP=0) via FMOV S0,S0 / D0,D0, then restore guest FPCR. */
        uint64_t fn_addr = th->kind == CPU_THUNK_F1 ? (uint64_t)(uintptr_t)th->leaf.f1
                         : th->kind == CPU_THUNK_F2 ? (uint64_t)(uintptr_t)th->leaf.f2
                         : th->kind == CPU_THUNK_D1 ? (uint64_t)(uintptr_t)th->leaf.d1
                                                    : (uint64_t)(uintptr_t)th->leaf.d2;
        for (int i = 6; i < 16; i += 2) em(&t, 0xAD000000u | (uint32_t)i << 15 | (uint32_t)(i + 1) << 10 | (uint32_t)R_CTX << 5 | (uint32_t)i);
        a_ldst(&t, 8, true, 12, R_CTX, CTX(fpcr_host), 17);
        em(&t, A_MSR_FPCR(12));
        a_movi(&t, 16, fn_addr);
        em(&t, A_BLR(16));
        em(&t, (th->kind == CPU_THUNK_F1 || th->kind == CPU_THUNK_F2) ? 0x1E204000u : 0x1E604000u); /* fmov s0,s0 / d0,d0 */
        a_ldst(&t, 8, true, 12, R_CTX, CTX(fpcr_guest), 17);
        em(&t, A_MSR_FPCR(12));
        for (int i = 6; i < 16; i += 2) em(&t, 0xAD400000u | (uint32_t)i << 15 | (uint32_t)(i + 1) << 10 | (uint32_t)R_CTX << 5 | (uint32_t)i);
    } else if (th->kind == CPU_THUNK_FAST3 && !a->cfg.no_abi) {
        /* Direct ARM64 leaf C fast-call thunk: uint64_t fn(rcx=x0, rdx=x1, r8=x2, user=x3, ctx=x4) -> RAX(x4).
         * Integer/NEON byte-copy helpers (memcpy/memmove/memset/memcmp) do not depend on FPCR, so avoid the ~20 ns
         * dual msr fpcr pipeline flush on the hot path.
         * Spill guest nonvolatile GPRs + rip into ctx before host_busy++ / call so stall dumps and
         * GetThreadContext during a blocking memHostBegin never observe stale registers. */
        static const uint8_t nv[9] = { CPU_RBX, CPU_RSP, CPU_RBP, CPU_RSI, CPU_RDI, CPU_R12, CPU_R13, CPU_R14, CPU_R15 };
        for (int i = 6; i < 16; i += 2) em(&t, 0xAD000000u | (uint32_t)i << 15 | (uint32_t)(i + 1) << 10 | (uint32_t)R_CTX << 5 | (uint32_t)i);
        for (int i = 0; i < 9; i++) a_ldst(&t, 8, false, G2H[nv[i]], R_CTX, CTX(gpr) + 8 * nv[i], 17);
        a_movi(&t, 9, rip); a_ldst(&t, 8, false, 9, R_CTX, CTX(rip), 17);
        a_ldst(&t, 4, true, 12, R_CTX, CTX(host_busy), 17);
        a_addsub_imm(&t, 0, false, false, 12, 12, 1);
        a_ldst(&t, 4, false, 12, R_CTX, CTX(host_busy), 17);
        if (a->cfg.tso != CPU_TSO_NONE) em(&t, A_DMB_ISH);
        a_movi(&t, 3, (uint64_t)(uintptr_t)th->user);
        a_mov(&t, 1, 4, R_CTX);
        a_movi(&t, 16, (uint64_t)(uintptr_t)th->leaf.fast3);
        em(&t, A_BLR(16));
        if (a->cfg.tso != CPU_TSO_NONE) em(&t, A_DMB_ISH);
        a_mov(&t, 1, 4, 0); /* guest RAX = x0 */
        a_ldst(&t, 4, true, 12, R_CTX, CTX(host_busy), 17);
        a_addsub_imm(&t, 0, true, false, 12, 12, 1);
        a_ldst(&t, 4, false, 12, R_CTX, CTX(host_busy), 17);
        for (int i = 6; i < 16; i += 2) em(&t, 0xAD400000u | (uint32_t)i << 15 | (uint32_t)(i + 1) << 10 | (uint32_t)R_CTX << 5 | (uint32_t)i);
    } else {
        bool leaf = is_math_thunk(th->kind) || th->kind == CPU_THUNK_FAST3;
        const void *fn = leaf ? (const void *)rt_leaf : (const void *)rt_user;
        a_movi(&t, 16, (uint64_t)(uintptr_t)fn);
        a_movi(&t, 10, (uint64_t)(uintptr_t)th);
        a_movi(&t, 11, rip);
        em(&t, 0x94000000u | ((uint32_t)(a->s_spill - t.p) & 0x3ffffff));
    }
    em(&t, 0xF8408400u | (uint32_t)R_SP << 5 | 9);                     /* pop return address */
    em(&t, 0xA9400000u | 11u << 10 | (uint32_t)R_SHADOW << 5 | 10u);
    a_rrr(&t, I_SUB, 1, 10, 10, 9);
    a_cbz(&t, 1, true, 10, 3);
    a_addsub_imm(&t, 1, false, false, R_SHADOW, R_SHADOW, 16);
    em(&t, A_RET(11));
    a_b(&t, (int)(a->s_dispatch - t.p));
    if (t.full) return false;
    sys_icache_invalidate(t.start, (size_t)(t.p - t.start) * 4);
    pend_ent pm = { rip, t.start };
    if (!map_add(a, sl, t.start, (uint32_t)(t.p - t.start), &pm, 1) ||
        !ht_put(a, rip, t.start, a->cfg.no_abi ? FL_ALL : 0, a->cfg.no_abi ? 0xffff : 0x003f)) return false;
    sl->cur = t.p;
    return true;
}
static cpu_status emit_thunk(cpu_aot *a, const thunk *th) { /* mu held */
    jit_write(true);
    bool ok = emit_thunk_at(a, th) || (a->cs->cur != a->cs->stubs_end && slab_new(a) && emit_thunk_at(a, th));
    jit_write(false);
    return ok ? CPU_OK : CPU_ERR_JIT_FULL;
}
static cpu_status add_thunk(cpu_aot *a, thunk v) {
    thunk *t = malloc(sizeof *t); /* stable address: user thunks point at it from generated code */
    if (!t) return CPU_ERR_NOMEM;
    *t = v;
    pthread_mutex_lock(&a->mu);
    cpu_status st = CPU_ERR_NOMEM;
    if (grow((void **)&a->thunks, &a->cap_thunks, a->nthunks, sizeof *a->thunks)) st = emit_thunk(a, t);
    if (!st) { a->thunks[a->nthunks++] = t; t = NULL; } /* re-registration appends: the later one wins, records stay alive for code that points at them */
    pthread_mutex_unlock(&a->mu);
    free(t);
    return st;
}
cpu_status cpu_aot_add_thunk2(cpu_aot *a, uint64_t rip, cpu_host_fn2 fn, void *user) {
    if (!fn) return CPU_ERR_INTERNAL;
    return add_thunk(a, (thunk){ .rip = rip, .kind = CPU_THUNK_GENERIC, .fn2 = fn, .user = user });
}
cpu_status cpu_aot_add_thunk_f1(cpu_aot *a, uint64_t rip, cpu_f1_fn fn) {
    if (!fn) return CPU_ERR_INTERNAL;
    return add_thunk(a, (thunk){ .rip = rip, .kind = CPU_THUNK_F1, .leaf = { .f1 = fn } });
}
cpu_status cpu_aot_add_thunk_f2(cpu_aot *a, uint64_t rip, cpu_f2_fn fn) {
    if (!fn) return CPU_ERR_INTERNAL;
    return add_thunk(a, (thunk){ .rip = rip, .kind = CPU_THUNK_F2, .leaf = { .f2 = fn } });
}
cpu_status cpu_aot_add_thunk_d1(cpu_aot *a, uint64_t rip, cpu_d1_fn fn) {
    if (!fn) return CPU_ERR_INTERNAL;
    return add_thunk(a, (thunk){ .rip = rip, .kind = CPU_THUNK_D1, .leaf = { .d1 = fn } });
}
cpu_status cpu_aot_add_thunk_d2(cpu_aot *a, uint64_t rip, cpu_d2_fn fn) {
    if (!fn) return CPU_ERR_INTERNAL;
    return add_thunk(a, (thunk){ .rip = rip, .kind = CPU_THUNK_D2, .leaf = { .d2 = fn } });
}
cpu_status cpu_aot_add_thunk_fast3(cpu_aot *a, uint64_t rip, cpu_fast3_fn fn, void *user) {
    if (!fn) return CPU_ERR_INTERNAL;
    return add_thunk(a, (thunk){ .rip = rip, .kind = CPU_THUNK_FAST3, .user = user, .leaf = { .fast3 = fn } });
}

/* thread context */
static void *ctx_mem(size_t n, size_t align) {
    void *p = NULL;
    if (posix_memalign(&p, align, n)) p = NULL;
    if (p) memset(p, 0, n);
    return p;
}
cpu_ctx *cpu_ctx_create(cpu_aot *a) {
    cpu_ctx *c = ctx_mem(sizeof *c, 128);
    uint8_t *sh = c ? ctx_mem(SHADOW_TOP + 16, SHADOW_TOP) : NULL;
    void *jc = sh ? ctx_mem(sizeof(jc_ent) << JC_BITS_DEFAULT, 128) : NULL;
    if (!jc) { free(sh); free(c); return NULL; }
    c->aot = a; c->shadow_mem = sh; c->jcache = (uint64_t)(uintptr_t)jc;
    cpu_ctx_flush(c);
    cpu_ctx_set_mxcsr(c, 0x1F80);
    cpu_ctx_set_flags(c, 0);
    pthread_mutex_lock(&g_list_mu);
    c->next = g_ctx_list; g_ctx_list = c;
    pthread_mutex_unlock(&g_list_mu);
    return c;
}
void cpu_ctx_destroy(cpu_ctx *c) {
    if (!c) return;
    pthread_mutex_lock(&g_list_mu);
    c->aot->st.dispatches += atomic_load_explicit(&c->dispatches, memory_order_relaxed);
    for (cpu_ctx **h = &g_ctx_list; *h; h = &(*h)->next) if (*h == c) { *h = c->next; break; }
    pthread_mutex_unlock(&g_list_mu);
    free(c->shadow_mem); free((void *)(uintptr_t)c->jcache); free(c);
}
void cpu_ctx_flush(cpu_ctx *c) {
    /* empty slots must not match any guest target (RIP 0 included): a matching shadow slot falls back to the
     * dispatcher, and jump-cache slots hold a key that hashes to a different slot */
    uint64_t *sh = (uint64_t *)(void *)c->shadow_mem;
    for (size_t i = 0; i < (SHADOW_TOP + 16) / 8; i += 2) { sh[i] = ~0ull; sh[i + 1] = (uint64_t)(uintptr_t)c->aot->s_dispatch; }
    c->shadow = (uint64_t)(uintptr_t)c->shadow_mem + SHADOW_TOP;
    jc_ent *j = (jc_ent *)(uintptr_t)c->jcache;
    for (size_t i = 0; i < (size_t)1 << JC_BITS_DEFAULT; i++) j[i] = (jc_ent){ i ? 0 : 1, NULL };
}
uint64_t *cpu_ctx_gpr(cpu_ctx *c) { return c->gpr; }
void *cpu_ctx_xmm(cpu_ctx *c) { return c->v; }
void cpu_ctx_get_ymm(const cpu_ctx *c, unsigned i, cpu_ymm *o) { memcpy(o->u8, c->v[i & 15], 16); memcpy(o->u8 + 16, c->v[16 + (i & 15)], 16); }
void cpu_ctx_set_ymm(cpu_ctx *c, unsigned i, const cpu_ymm *o) { memcpy(c->v[i & 15], o->u8, 16); memcpy(c->v[16 + (i & 15)], o->u8 + 16, 16); }
uint32_t cpu_ctx_flags(const cpu_ctx *c) {
    uint32_t n = (uint32_t)(c->nzcv >> 28), f = 0;
    if (n & 8) f |= CPU_SF;
    if (n & 4) f |= CPU_ZF;
    if (!(n & 2)) f |= CPU_CF;
    if (n & 1) f |= CPU_OF;
    if (!(__builtin_popcount((uint32_t)c->pf & 0xff) & 1)) f |= CPU_PF;
    return f;
}
void cpu_ctx_set_flags(cpu_ctx *c, uint32_t f) {
    c->nzcv = (uint64_t)((f & CPU_SF ? 8u : 0) | (f & CPU_ZF ? 4u : 0) | (f & CPU_CF ? 0 : 2u) | (f & CPU_OF ? 1u : 0)) << 28;
    c->pf = f & CPU_PF ? 0 : 1;
}
void cpu_ctx_set_gs(cpu_ctx *c, uint64_t b) { c->gs_base = b; }
void cpu_ctx_set_mxcsr(cpu_ctx *c, uint32_t m) {
    static const uint8_t rm[4] = { 0, 2, 1, 3 };
    c->mxcsr = m;
    c->fpcr_guest = 6 /* AH|NEP */ | (m >> 15 & 1) << 24 /* FZ */ | (m >> 6 & 1) /* FIZ */ | (uint64_t)rm[(m >> 13) & 3] << 22;
}

static cpu_status run(cpu_ctx *c, uint64_t rip, bool push, cpu_error *err) {
    cpu_aot *a = c->aot;
    uint32_t *h = NULL;
    if (err) memset(err, 0, sizeof *err);
    memset(&c->err, 0, sizeof c->err);
    if ((a->cfg.tso == CPU_TSO_HW || a->cfg.ask_order) && !cpu_order_ask()) {
        fail(&c->err, CPU_ERR_ORDER, "this thread is refused the processor's x86 order: no translated code runs on it");
        if (err) *err = c->err;
        return CPU_ERR_ORDER;
    }
    uint32_t tid = atomic_load(&c->tid);
    atomic_store(&c->tid, pthread_mach_thread_np(pthread_self()));
    /* Entries and indirect jumps share the lock-free lookup for translated blocks. */
    cpu_status st = CPU_OK;
    h = ht_find_lockfree(a, rip);
    if (!h) {
        c->host_busy++; /* reading code bytes may fault too; the callback can fix that up but not raise */
        pthread_mutex_lock(&a->mu);
        st = ensure(a, rip, &h, &c->err);
        pthread_mutex_unlock(&a->mu);
        c->host_busy--;
    }
    if (st) { atomic_store(&c->tid, tid); if (err) *err = c->err; return st; }
    uint64_t sp = c->gpr[CPU_RSP];
    if (sp & 7) atomic_store(&c->tid, tid);
    if (sp & 7) return fail(err, CPU_ERR_MISALIGNED, "guest RSP not 8-byte aligned");
    if (push) {
        sp -= 8;
        *(uint64_t *)(uintptr_t)sp = MAGIC_RET;
        c->gpr[CPU_RSP] = sp;
    }
    c->status = 0;
    uint64_t fh = c->fpcr_host, hs = c->host_sp; /* nested calls */
    uint32_t busy = c->host_busy;
    c->host_busy = 0;
    a->enter(c, h);
    atomic_store(&c->tid, tid);
    c->host_busy = busy; c->fpcr_host = fh; c->host_sp = hs;
    st = (cpu_status)c->status;
    if (st && err) {
        if (c->err.status == st) *err = c->err;
        else {
            err->status = st; err->rip = c->err_rip; err->aux = c->err_aux;
            pthread_mutex_lock(&a->mu);
            const code_range *cr = range_of(a, c->err_rip);
            size_t n = cr ? (size_t)(cr->hi - c->err_rip) : 0;
            pthread_mutex_unlock(&a->mu);
            if (n) { x86_insn in; n = n > 15 ? 15 : n;
                if (x86_decode((const uint8_t *)(uintptr_t)c->err_rip, n, c->err_rip, &in) == DEC_OK && st != CPU_ERR_UNKNOWN_OP) n = in.len;
                err->nbytes = (uint8_t)n; memcpy(err->bytes, (const void *)(uintptr_t)c->err_rip, n); }
            char hex[48] = "";
            for (unsigned i = 0; i < err->nbytes; i++) snprintf(hex + 3 * i, 4, "%02x ", err->bytes[i]);
            snprintf(err->msg, sizeof err->msg, "%s at guest RIP 0x%llx: %s", cpu_status_name(st), (unsigned long long)c->err_rip, hex);
        }
    }
    return st;
}
cpu_status cpu_call(cpu_ctx *c, uint64_t rip, cpu_error *err) { return run(c, rip, true, err); }
cpu_status cpu_resume(cpu_ctx *c, uint64_t rip, cpu_error *err) { return run(c, rip, false, err); }

/* helpers (state is in ctx) */
cpu_status h_cpuid(cpu_ctx *c, uint64_t arg) { /* Zen 2 class: SSE4.2/AVX2/FMA/F16C/BMI1-2/LZCNT/POPCNT/MOVBE/CX16 */
    (void)arg;
    uint32_t l = (uint32_t)c->gpr[CPU_RAX], a = 0, b = 0, cx = 0, d = 0;
    switch (l) {
    case 0: a = 0xD; b = 0x68747541; d = 0x69746E65; cx = 0x444D4163; break;
    case 1: a = 0x00870F10; b = 8u << 16 | 8u << 8; cx = 1u | 1u << 9 | 1u << 12 | 1u << 13 | 1u << 19 | 1u << 20 | 1u << 22 | 1u << 23 | 1u << 26 | 1u << 27 | 1u << 28 | 1u << 29;
        d = 1u << 4 | 1u << 8 | 1u << 15 | 1u << 23 | 1u << 24 | 1u << 25 | 1u << 26; break;
    case 7: if (!(uint32_t)c->gpr[CPU_RCX]) b = 1u << 3 | 1u << 5 | 1u << 8; break;
    case 0xD: a = 7; b = 832; cx = 832; break;
    case 0x80000000u: a = 0x80000001u; break;
    case 0x80000001u: cx = 1u | 1u << 5 | 1u << 8; d = 1u << 11 | 1u << 20 | 1u << 29; break;
    default: break;
    }
    c->gpr[CPU_RAX] = a; c->gpr[CPU_RBX] = b; c->gpr[CPU_RCX] = cx; c->gpr[CPU_RDX] = d;
    return CPU_OK;
}
cpu_status h_rdtsc(cpu_ctx *c, uint64_t p) {
    uint64_t t = now_ns();
    t = t * 3 + (t >> 2) * 2 + (t >> 4) * 1; /* ~3.5625 GHz invariant TSC */
    c->gpr[CPU_RAX] = (uint32_t)t; c->gpr[CPU_RDX] = t >> 32;
    if (p) c->gpr[CPU_RCX] = 0;
    return CPU_OK;
}
cpu_status h_xgetbv(cpu_ctx *c, uint64_t p) { (void)p; c->gpr[CPU_RAX] = 7; c->gpr[CPU_RDX] = 0; return CPU_OK; }
cpu_status h_ldmxcsr(cpu_ctx *c, uint64_t p) { (void)p; cpu_ctx_set_mxcsr(c, *(uint32_t *)(uintptr_t)c->ea); __asm__ volatile("msr fpsr, xzr"); return CPU_OK; }
cpu_status h_stmxcsr(cpu_ctx *c, uint64_t p) {
    (void)p; uint64_t f; __asm__ volatile("mrs %0, fpsr" : "=r"(f));
    uint32_t m = c->mxcsr;
    m |= (f & 1) | (f >> 7 & 1) << 1 | (f >> 1 & 1) << 2 | (f >> 2 & 1) << 3 | (f >> 3 & 1) << 4 | (f >> 4 & 1) << 5;
    *(uint32_t *)(uintptr_t)c->ea = m;
    return CPU_OK;
}
cpu_status h_div128(cpu_ctx *c, uint64_t sg) {
    uint64_t b = c->ea, lo = c->gpr[CPU_RAX], hi = c->gpr[CPU_RDX];
    if (!b) return CPU_ERR_DIVIDE;
    if (!sg) {
        if (hi >= b) return CPU_ERR_DIVIDE;
        unsigned __int128 n = (unsigned __int128)hi << 64 | lo;
        c->gpr[CPU_RAX] = (uint64_t)(n / b); c->gpr[CPU_RDX] = (uint64_t)(n % b);
    } else {
        __int128 n = (__int128)((unsigned __int128)hi << 64 | lo); int64_t d = (int64_t)b;
        if (d == -1 && hi == 1ull << 63 && !lo) return CPU_ERR_DIVIDE;
        __int128 q = n / d;
        if (q != (int64_t)q) return CPU_ERR_DIVIDE;
        c->gpr[CPU_RAX] = (uint64_t)q; c->gpr[CPU_RDX] = (uint64_t)(n % d);
    }
    return CPU_OK;
}
cpu_status h_pushf(cpu_ctx *c, uint64_t p) { (void)p; c->gpr[CPU_RSP] -= 8; *(uint64_t *)(uintptr_t)c->gpr[CPU_RSP] = cpu_ctx_flags(c) | 0x202; return CPU_OK; }
cpu_status h_popf(cpu_ctx *c, uint64_t p) {
    (void)p; uint64_t f = *(uint64_t *)(uintptr_t)c->gpr[CPU_RSP];
    if (f & 0x500) return CPU_ERR_PRIV; /* TF / DF unsupported: never silently ignored */
    c->gpr[CPU_RSP] += 8; cpu_ctx_set_flags(c, (uint32_t)f);
    return CPU_OK;
}
cpu_status h_string(cpu_ctx *c, uint64_t arg) {
    size_t sz = arg & 0xff, n = arg & 0x100 ? c->gpr[CPU_RCX] : 1;
    uint8_t *d = (uint8_t *)(uintptr_t)c->gpr[CPU_RDI];
    bool tso = c->aot->cfg.tso != CPU_TSO_NONE;
    if (tso) __asm__ volatile("dmb ish");
    if (arg & 0x200) {
        const uint8_t *p = (const uint8_t *)(uintptr_t)c->gpr[CPU_RSI];
        if (d + n * sz <= p || p + n * sz <= d) memcpy(d, p, n * sz);
        else for (size_t i = 0; i < n; i++) memmove(d + i * sz, p + i * sz, sz); /* ascending element order */
        c->gpr[CPU_RSI] += n * sz;
    } else {
        uint64_t v = c->gpr[CPU_RAX];
        if (sz == 1) memset(d, (int)(v & 0xff), n);
        else for (size_t i = 0; i < n; i++) memcpy(d + i * sz, &v, sz);
    }
    if (tso) __asm__ volatile("dmb ish");
    c->gpr[CPU_RDI] += n * sz;
    if (arg & 0x100) c->gpr[CPU_RCX] = 0;
    return CPU_OK;
}
cpu_status h_maskmov(cpu_ctx *c, uint64_t arg) {
    unsigned es = arg & 0xff, bytes = arg & 0x200 ? 32 : 16, r = (arg >> 16) & 15, m = (arg >> 24) & 15;
    bool st = arg & 0x100;
    uint8_t *p = (uint8_t *)(uintptr_t)c->ea;
    cpu_ymm mask, v;
    cpu_ctx_get_ymm(c, m, &mask);
    if (st) cpu_ctx_get_ymm(c, r, &v); else memset(&v, 0, sizeof v);
    for (unsigned i = 0; i < bytes; i += es)
        if (mask.u8[i + es - 1] & 0x80) { if (st) memcpy(p + i, v.u8 + i, es); else memcpy(v.u8 + i, p + i, es); }
    if (!st) cpu_ctx_set_ymm(c, r, &v);
    return CPU_OK;
}
cpu_status h_pcmpstr(cpu_ctx *c, uint64_t arg) { /* PCMP{E,I}STR{I,M}: op 0 ESTRI 1 ESTRM 2 ISTRI 3 ISTRM */
    unsigned op = arg & 0xff, imm = (arg >> 8) & 0xff, r1 = (arg >> 16) & 15, r2 = (arg >> 24) & 15;
    const uint8_t *a = c->v[r1], *b = arg >> 32 & 1 ? c->xscr : c->v[r2];
    int w = imm & 1 ? 2 : 1, n = 16 / w, va[16], vb[16], la = 0, lb = 0;
    for (int i = 0; i < n; i++) {
        uint32_t x = 0, y = 0;
        memcpy(&x, a + i * w, (size_t)w); memcpy(&y, b + i * w, (size_t)w);
        if (imm & 2) { va[i] = w == 1 ? (int8_t)x : (int16_t)x; vb[i] = w == 1 ? (int8_t)y : (int16_t)y; } else { va[i] = (int)x; vb[i] = (int)y; }
    }
    if (op < 2) {
        int64_t xa = arg >> 34 & 1 ? (int64_t)c->gpr[CPU_RAX] : (int32_t)c->gpr[CPU_RAX], xd = arg >> 34 & 1 ? (int64_t)c->gpr[CPU_RDX] : (int32_t)c->gpr[CPU_RDX];
        uint64_t ua = xa < 0 ? 0 - (uint64_t)xa : (uint64_t)xa, ud = xd < 0 ? 0 - (uint64_t)xd : (uint64_t)xd;
        la = ua > (uint64_t)n ? n : (int)ua; lb = ud > (uint64_t)n ? n : (int)ud;
    } else { while (la < n && va[la]) la++; while (lb < n && vb[lb]) lb++; }
    uint32_t res = 0;
    for (int j = 0; j < n; j++) {
        int bit = 0;
        switch (imm >> 2 & 3) {
        case 0: for (int i = 0; i < la; i++) if (j < lb && va[i] == vb[j]) bit = 1; break;
        case 1: for (int i = 0; i + 1 < la; i += 2) if (j < lb && va[i] <= vb[j] && vb[j] <= va[i + 1]) bit = 1; break;
        case 2: bit = j < la && j < lb ? va[j] == vb[j] : j >= la && j >= lb; break;
        case 3: bit = 1; for (int i = 0; i + j < n && i < la; i++) if (i + j >= lb || va[i] != vb[i + j]) { bit = 0; break; } break;
        }
        res |= (uint32_t)bit << j;
    }
    uint32_t all = (1u << n) - 1;
    if ((imm >> 4 & 3) == 1) res ^= all;
    else if ((imm >> 4 & 3) == 3) for (int j = 0; j < lb; j++) res ^= 1u << j;
    uint32_t fl = (res ? CPU_CF : 0) | (lb < n ? CPU_ZF : 0) | (la < n ? CPU_SF : 0) | (res & 1 ? CPU_OF : 0);
    if (op & 1) {
        uint8_t out[16] = { 0 };
        if (imm & 0x40) { for (int j = 0; j < n; j++) if (res >> j & 1) memset(out + j * w, 0xff, (size_t)w); } else memcpy(out, &res, 2);
        memcpy(c->v[0], out, 16);
        if (arg >> 33 & 1) memset(c->v[16], 0, 16);
    } else c->gpr[CPU_RCX] = res ? (uint64_t)(imm & 0x40 ? 31 - __builtin_clz(res) : __builtin_ctz(res)) : (uint64_t)n;
    cpu_ctx_set_flags(c, fl);
    return CPU_OK;
}
