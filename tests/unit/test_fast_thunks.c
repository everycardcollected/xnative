// The thunks from translated code straight into C, CPU only: 1. maths (CPU_THUNK_F1/F2/D1/D2): bit for bit as libm, with the whole Win64 ABI and FPCR
// kept; 2. CPU_THUNK_FAST3 for memcpy, memmove, memset and memcmp: 0 to 70 KB, overlapping both ways, unaligned, across pages, refused on protected
// pages, and the same results with the switch off; 3. the general trampoline: cpu_ctx_xmm, m30GlueInvokeIdx, LastError; 4. times with 1 and 4 threads
// against the general trampoline; 5. --neg.
#define _DARWIN_C_SOURCE 1
#include "cpu_aot.h"
#include "m30_glue.h"

#include <float.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>

static int g_ok, g_fail;
#define CK(cond, ...) do { \
    if (cond) g_ok++; \
    else { g_fail++; fprintf(stderr, "FAIL [%s:%d]: ", __func__, __LINE__); fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } \
} while (0)

static uint64_t now_ns(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

static uint32_t f32_bits(float v) { uint32_t u; memcpy(&u, &v, 4); return u; }
static uint64_t f64_bits(double v) { uint64_t u; memcpy(&u, &v, 8); return u; }
static bool f32_same(float got, float want) {
    if (isnan(want)) return isnan(got);
    return f32_bits(got) == f32_bits(want);
}
static bool f64_same(double got, double want) {
    if (isnan(want)) return isnan(got);
    return f64_bits(got) == f64_bits(want);
}

/* 1. Maths thunks (F1/F2/D1/D2) and the ABI */

static void test_fast_math_thunks(bool no_abi_mode) {
    cpu_aot *a = cpu_aot_create(&(cpu_config){
        .tso = CPU_TSO_ELIDED, .tso_rcpc = true, .tso_split_vec = true, .no_abi = no_abi_mode
    }, NULL);
    CK(a != NULL, "create aot (no_abi=%d)", (int)no_abi_mode);

    size_t arena_sz = 1u << 20;
    uint8_t *arena = mmap(NULL, arena_sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    CK(arena != MAP_FAILED, "mmap arena");
    uint8_t *code = arena + 0x1000;
    uint64_t stk_top = (uint64_t)(uintptr_t)(arena + arena_sz - 0x1000);

    /* Guest wrapper: sub rsp, 40; call rax; add rsp, 40; ret
     * Calls thunk address passed in RAX while preserving all Win64 callee-saved GPRs and XMM6..XMM15. */
    static const uint8_t call_rax_wrapper[] = {
        0x48, 0x83, 0xEC, 0x28, /* sub rsp, 40 */
        0xFF, 0xD0,             /* call rax */
        0x48, 0x83, 0xC4, 0x28, /* add rsp, 40 */
        0xC3                    /* ret */
    };
    memcpy(code, call_rax_wrapper, sizeof call_rax_wrapper);

    /* Guest wrapper 2: calls thunk in RAX, then executes cvtss2si eax, xmm2 (uses guest MXCSR rounding mode) */
    uint8_t *code_fpcr = code + 0x100;
    static const uint8_t call_and_round[] = {
        0x48, 0x83, 0xEC, 0x28, /* sub rsp, 40 */
        0xFF, 0xD0,             /* call rax */
        0xF3, 0x0F, 0x2D, 0xC2, /* cvtss2si eax, xmm2 */
        0x48, 0x83, 0xC4, 0x28, /* add rsp, 40 */
        0xC3                    /* ret */
    };
    memcpy(code_fpcr, call_and_round, sizeof call_and_round);

    CK(cpu_aot_add_code(a, (uint64_t)(uintptr_t)code, 0x1000, 0, NULL, 0) == CPU_OK, "add_code");

    /* Register NULL function pointers must fail cleanly */
    CK(cpu_aot_add_thunk_f1(a, 0x7000000010ull, NULL) == CPU_ERR_INTERNAL, "null f1 refused");
    CK(cpu_aot_add_thunk_f2(a, 0x7000000020ull, NULL) == CPU_ERR_INTERNAL, "null f2 refused");
    CK(cpu_aot_add_thunk_d1(a, 0x7000000030ull, NULL) == CPU_ERR_INTERNAL, "null d1 refused");
    CK(cpu_aot_add_thunk_d2(a, 0x7000000040ull, NULL) == CPU_ERR_INTERNAL, "null d2 refused");
    CK(cpu_aot_add_thunk_fast3(a, 0x7000000050ull, NULL, NULL) == CPU_ERR_INTERNAL, "null fast3 refused");

    static const struct { const char *name; cpu_f1_fn fn; } kF1[] = {
        {"exp2f", exp2f}, {"expf", expf}, {"cosf", cosf}, {"sinf", sinf}, {"tanf", tanf},
        {"acosf", acosf}, {"asinf", asinf}, {"atanf", atanf}, {"logf", logf}, {"log2f", log2f},
        {"log10f", log10f}, {"cbrtf", cbrtf}, {"ceilf", ceilf}, {"floorf", floorf}, {"truncf", truncf},
        {"roundf", roundf}, {"sqrtf", sqrtf}, {"erff", erff}, {"sinhf", sinhf},
    };
    static const struct { const char *name; cpu_f2_fn fn; } kF2[] = {
        {"fmodf", fmodf}, {"atan2f", atan2f}, {"powf", powf}, {"remainderf", remainderf},
        {"nextafterf", nextafterf}, {"hypotf", hypotf}, {"copysignf", copysignf},
    };
    static const struct { const char *name; cpu_d1_fn fn; } kD1[] = {
        {"exp2", exp2}, {"exp", exp}, {"cos", cos}, {"sin", sin}, {"tan", tan},
        {"acos", acos}, {"asin", asin}, {"atan", atan}, {"log", log}, {"log2", log2}, {"sqrt", sqrt},
    };
    static const struct { const char *name; cpu_d2_fn fn; } kD2[] = {
        {"fmod", fmod}, {"atan2", atan2}, {"pow", pow}, {"hypot", hypot},
    };

    uint64_t va_base = 0x7100000000ull;
    uint64_t f1_va[32], f2_va[16], d1_va[16], d2_va[16];
    for (size_t i = 0; i < sizeof kF1 / sizeof *kF1; i++) {
        f1_va[i] = va_base; va_base += 16;
        CK(cpu_aot_add_thunk_f1(a, f1_va[i], kF1[i].fn) == CPU_OK, "add f1 %s", kF1[i].name);
    }
    for (size_t i = 0; i < sizeof kF2 / sizeof *kF2; i++) {
        f2_va[i] = va_base; va_base += 16;
        CK(cpu_aot_add_thunk_f2(a, f2_va[i], kF2[i].fn) == CPU_OK, "add f2 %s", kF2[i].name);
    }
    for (size_t i = 0; i < sizeof kD1 / sizeof *kD1; i++) {
        d1_va[i] = va_base; va_base += 16;
        CK(cpu_aot_add_thunk_d1(a, d1_va[i], kD1[i].fn) == CPU_OK, "add d1 %s", kD1[i].name);
    }
    for (size_t i = 0; i < sizeof kD2 / sizeof *kD2; i++) {
        d2_va[i] = va_base; va_base += 16;
        CK(cpu_aot_add_thunk_d2(a, d2_va[i], kD2[i].fn) == CPU_OK, "add d2 %s", kD2[i].name);
    }

    const float fvals[] = {
        0.0f, -0.0f, 1.0f, -1.0f, 0.5f, -0.5f, 2.7182818f, -3.1415926f, 100.25f,
        1e-40f, -1e-40f, FLT_MIN, FLT_MAX, -FLT_MAX, INFINITY, -INFINITY, NAN, -NAN
    };
    const double dvals[] = {
        0.0, -0.0, 1.0, -1.0, 0.5, -0.5, 2.718281828459045, -3.141592653589793, 100.25,
        1e-315, -1e-315, DBL_MIN, DBL_MAX, -DBL_MAX, (double)INFINITY, -(double)INFINITY, (double)NAN
    };

    cpu_ctx *c = cpu_ctx_create(a);
    uint64_t *g = cpu_ctx_gpr(c);
    cpu_error err;

    /* Set canary values in all Win64 nonvolatile GPRs and XMM6..XMM15 */
    static const int nv_gpr[8] = { CPU_RBX, CPU_RBP, CPU_RSI, CPU_RDI, CPU_R12, CPU_R13, CPU_R14, CPU_R15 };
    uint64_t g_can[8];
    cpu_ymm x_can[10];
    for (int i = 0; i < 8; i++) g_can[i] = 0xCAFEBABE12340000ull + (uint64_t)i * 0x11111ull;
    for (int i = 0; i < 10; i++) {
        x_can[i].u64[0] = 0x1122334455660000ull + (uint64_t)i * 0x101ull;
        x_can[i].u64[1] = 0xAABBCCDDEEFF0000ull + (uint64_t)i * 0x202ull;
        x_can[i].u64[2] = 0; x_can[i].u64[3] = 0;
    }

    /* F1 sweep + ABI verification */
    for (size_t fi = 0; fi < sizeof kF1 / sizeof *kF1; fi++) {
        for (size_t vi = 0; vi < sizeof fvals / sizeof *fvals; vi++) {
            float x = fvals[vi];
            float want = kF1[fi].fn(x);
            for (int i = 0; i < 8; i++) g[nv_gpr[i]] = g_can[i];
            for (int i = 0; i < 10; i++) cpu_ctx_set_ymm(c, (unsigned)(6 + i), &x_can[i]);
            /* Pre-fill XMM0 upper 96 bits with garbage to prove upper bits are zeroed on return. */
            cpu_ymm y0 = { .u32 = { f32_bits(x), 0xDEADBEEFu, 0xCAFEBABEu, 0xBAADF00Du, 0, 0, 0, 0 } };
            cpu_ctx_set_ymm(c, 0, &y0);
            g[CPU_RAX] = f1_va[fi];
            g[CPU_RSP] = stk_top;
            CK(cpu_call(c, (uint64_t)(uintptr_t)code, &err) == CPU_OK, "f1 %s(%g): %s", kF1[fi].name, x, err.msg);
            cpu_ymm out; cpu_ctx_get_ymm(c, 0, &out);
            CK(f32_same(out.f[0], want), "f1 %s(%g): got 0x%08x want 0x%08x", kF1[fi].name, x, out.u32[0], f32_bits(want));
            CK(out.u32[1] == 0 && out.u32[2] == 0 && out.u32[3] == 0,
               "f1 %s upper 96 bits zeroed: %08x %08x %08x", kF1[fi].name, out.u32[1], out.u32[2], out.u32[3]);
            CK(g[CPU_RSP] == stk_top, "f1 %s RSP preserved", kF1[fi].name);
            for (int i = 0; i < 8; i++) CK(g[nv_gpr[i]] == g_can[i], "f1 %s nv GPR %d preserved", kF1[fi].name, i);
            for (int i = 0; i < 10; i++) {
                cpu_ymm got; cpu_ctx_get_ymm(c, (unsigned)(6 + i), &got);
                CK(got.u64[0] == x_can[i].u64[0] && got.u64[1] == x_can[i].u64[1],
                   "f1 %s XMM%d preserved", kF1[fi].name, 6 + i);
            }
        }
    }

    /* F2 sweep */
    for (size_t fi = 0; fi < sizeof kF2 / sizeof *kF2; fi++) {
        for (size_t ai = 0; ai < 10; ai++) {
            for (size_t bi = 0; bi < 10; bi++) {
                float x = fvals[(ai * 3) % (sizeof fvals / sizeof *fvals)];
                float y = fvals[(bi * 5 + 1) % (sizeof fvals / sizeof *fvals)];
                float want = kF2[fi].fn(x, y);
                cpu_ymm y0 = { .u32 = { f32_bits(x), 0x11111111u, 0x22222222u, 0x33333333u, 0, 0, 0, 0 } };
                cpu_ymm y1 = { .u32 = { f32_bits(y), 0x44444444u, 0x55555555u, 0x66666666u, 0, 0, 0, 0 } };
                cpu_ctx_set_ymm(c, 0, &y0); cpu_ctx_set_ymm(c, 1, &y1);
                g[CPU_RAX] = f2_va[fi]; g[CPU_RSP] = stk_top;
                CK(cpu_call(c, (uint64_t)(uintptr_t)code, &err) == CPU_OK, "f2 %s: %s", kF2[fi].name, err.msg);
                cpu_ymm out; cpu_ctx_get_ymm(c, 0, &out);
                CK(f32_same(out.f[0], want), "f2 %s(%g,%g): got 0x%08x want 0x%08x", kF2[fi].name, x, y, out.u32[0], f32_bits(want));
                CK(out.u32[1] == 0 && out.u32[2] == 0 && out.u32[3] == 0, "f2 %s upper 96 bits zeroed", kF2[fi].name);
            }
        }
    }

    /* D1 sweep */
    for (size_t fi = 0; fi < sizeof kD1 / sizeof *kD1; fi++) {
        for (size_t vi = 0; vi < sizeof dvals / sizeof *dvals; vi++) {
            double x = dvals[vi];
            double want = kD1[fi].fn(x);
            cpu_ymm y0 = { .u64 = { f64_bits(x), 0xDEADBEEFCAFEBABEull, 0, 0 } };
            cpu_ctx_set_ymm(c, 0, &y0);
            g[CPU_RAX] = d1_va[fi]; g[CPU_RSP] = stk_top;
            CK(cpu_call(c, (uint64_t)(uintptr_t)code, &err) == CPU_OK, "d1 %s: %s", kD1[fi].name, err.msg);
            cpu_ymm out; cpu_ctx_get_ymm(c, 0, &out);
            CK(f64_same(out.d[0], want), "d1 %s(%g): got 0x%016llx want 0x%016llx",
               kD1[fi].name, x, (unsigned long long)out.u64[0], (unsigned long long)f64_bits(want));
            CK(out.u64[1] == 0, "d1 %s upper 64 bits zeroed", kD1[fi].name);
        }
    }

    /* D2 sweep */
    for (size_t fi = 0; fi < sizeof kD2 / sizeof *kD2; fi++) {
        for (size_t ai = 0; ai < 8; ai++) {
            for (size_t bi = 0; bi < 8; bi++) {
                double x = dvals[(ai * 3) % (sizeof dvals / sizeof *dvals)];
                double y = dvals[(bi * 5 + 1) % (sizeof dvals / sizeof *dvals)];
                double want = kD2[fi].fn(x, y);
                cpu_ymm y0 = { .u64 = { f64_bits(x), 0xAAAAAAAA55555555ull, 0, 0 } };
                cpu_ymm y1 = { .u64 = { f64_bits(y), 0xBBBBBBBB66666666ull, 0, 0 } };
                cpu_ctx_set_ymm(c, 0, &y0); cpu_ctx_set_ymm(c, 1, &y1);
                g[CPU_RAX] = d2_va[fi]; g[CPU_RSP] = stk_top;
                CK(cpu_call(c, (uint64_t)(uintptr_t)code, &err) == CPU_OK, "d2 %s: %s", kD2[fi].name, err.msg);
                cpu_ymm out; cpu_ctx_get_ymm(c, 0, &out);
                CK(f64_same(out.d[0], want), "d2 %s(%g,%g): got 0x%016llx want 0x%016llx",
                   kD2[fi].name, x, y, (unsigned long long)out.u64[0], (unsigned long long)f64_bits(want));
                CK(out.u64[1] == 0, "d2 %s upper 64 bits zeroed", kD2[fi].name);
            }
        }
    }

    // The guest's rounding mode survives the thunk: MXCSR = toward zero (0x6000) | masked (0x1F80) | FTZ (0x8000) = 0xFF80. Call exp2f(1.5f), which
    // must still equal the host's libm, then cvtss2si of 1.9f, which must give 1 (to nearest it would give 2).
    cpu_ctx_set_mxcsr(c, 0xFF80u);
    cpu_ymm y0 = { .f = { 1.5f, 0, 0, 0, 0, 0, 0, 0 } };
    cpu_ymm y2 = { .f = { 1.9f, 0, 0, 0, 0, 0, 0, 0 } };
    // 1.9f goes into XMM6, which the call keeps (XMM2 it may change): cvtss2si eax, xmm6 (F3 0F 2D C6).
    static const uint8_t call_and_round_xmm6[] = {
        0x48, 0x83, 0xEC, 0x28, /* sub rsp, 40 */
        0xFF, 0xD0,             /* call rax */
        0xF3, 0x0F, 0x2D, 0xC6, /* cvtss2si eax, xmm6 */
        0x48, 0x83, 0xC4, 0x28, /* add rsp, 40 */
        0xC3                    /* ret */
    };
    uint8_t *code_fpcr6 = code + 0x200;
    memcpy(code_fpcr6, call_and_round_xmm6, sizeof call_and_round_xmm6);
    cpu_ctx_set_ymm(c, 0, &y0);
    cpu_ctx_set_ymm(c, 6, &y2);
    g[CPU_RAX] = f1_va[0]; /* exp2f */
    g[CPU_RSP] = stk_top;
    CK(cpu_call(c, (uint64_t)(uintptr_t)code_fpcr6, &err) == CPU_OK, "fpcr preserve: %s", err.msg);
    cpu_ymm out; cpu_ctx_get_ymm(c, 0, &out);
    CK(f32_same(out.f[0], exp2f(1.5f)), "exp2f under guest RTZ+FTZ matches host libm");
    CK((int32_t)g[CPU_RAX] == 1, "guest MXCSR RTZ preserved after fast math thunk (got %d want 1)", (int32_t)g[CPU_RAX]);
    cpu_ctx_set_mxcsr(c, 0x1F80u);
    cpu_ctx_set_ymm(c, 0, &y0);
    cpu_ctx_set_ymm(c, 6, &y2);
    g[CPU_RAX] = f1_va[0]; g[CPU_RSP] = stk_top;
    CK(cpu_call(c, (uint64_t)(uintptr_t)code_fpcr6, &err) == CPU_OK, "fpcr default: %s", err.msg);
    CK((int32_t)g[CPU_RAX] == 2, "guest MXCSR RN-even returns 2 (got %d)", (int32_t)g[CPU_RAX]);

    cpu_ctx_destroy(c);
    cpu_aot_destroy(a);
    munmap(arena, arena_sz);
}

/* 2. Fast mem* Thunks (CPU_THUNK_FAST3) + Guarded Coherence Page Fallback + m30_glue Parity */

typedef struct {
    uint8_t *buf;
    uint64_t base;
    size_t size;
    uint8_t guard_page[64]; /* 1 = write-tracked / guarded coherence page (try_move/try_fill must refuse) */
    uint64_t try_move_hits, try_move_refusals;
    uint64_t try_fill_hits, try_fill_refusals;
    uint64_t try_cmp_hits, try_cmp_refusals;
    uint64_t fallback_writes, fallback_reads;
    uint64_t fallback_hp_straddles;
    uint64_t faults;
} GuardMem;

static int gm_has_guard(const GuardMem *gm, uint64_t va, uint64_t n) {
    if (va < gm->base || va - gm->base > gm->size || n > gm->size - (va - gm->base)) return -1;
    uint64_t p0 = (va - gm->base) / 65536u;
    uint64_t p1 = (va - gm->base + n - 1) / 65536u;
    for (uint64_t p = p0; p <= p1; p++) if (p < 64 && gm->guard_page[p]) return 1;
    return 0;
}

static int gm_try_move(void *ctx, uint64_t dst, uint64_t src, uint64_t n) {
    GuardMem *gm = ctx;
    if (!n || n > 4096 || (dst - gm->base) / 65536u != (dst - gm->base + n - 1) / 65536u ||
        (src - gm->base) / 65536u != (src - gm->base + n - 1) / 65536u ||
        gm_has_guard(gm, dst, n) != 0 || gm_has_guard(gm, src, n) != 0) {
        gm->try_move_refusals++;
        return 0;
    }
    memmove(gm->buf + (dst - gm->base), gm->buf + (src - gm->base), (size_t)n);
    gm->try_move_hits++;
    return 1;
}

static int gm_try_fill(void *ctx, uint64_t dst, uint8_t val, uint64_t n) {
    GuardMem *gm = ctx;
    if (!n || n > 4096 || (dst - gm->base) / 65536u != (dst - gm->base + n - 1) / 65536u ||
        gm_has_guard(gm, dst, n) != 0) {
        gm->try_fill_refusals++;
        return 0;
    }
    memset(gm->buf + (dst - gm->base), val, (size_t)n);
    gm->try_fill_hits++;
    return 1;
}

static int gm_try_cmp(GuardMem *gm, uint64_t a, uint64_t b, uint64_t n, int *out) {
    if (!n || n > 4096 || (a - gm->base) / 65536u != (a - gm->base + n - 1) / 65536u ||
        (b - gm->base) / 65536u != (b - gm->base + n - 1) / 65536u ||
        gm_has_guard(gm, a, n) != 0 || gm_has_guard(gm, b, n) != 0) {
        gm->try_cmp_refusals++;
        return 0;
    }
    *out = memcmp(gm->buf + (a - gm->base), gm->buf + (b - gm->base), (size_t)n);
    gm->try_cmp_hits++;
    return 1;
}

static int gm_host_read(GuardMem *gm, uint64_t va, void *dst, uint64_t n) {
    if (gm_has_guard(gm, va, n) < 0) { gm->faults++; return 0; }
    gm->fallback_reads++;
    memcpy(dst, gm->buf + (va - gm->base), (size_t)n);
    return 1;
}

static int gm_host_write(GuardMem *gm, uint64_t va, const void *src, uint64_t n) {
    if (gm_has_guard(gm, va, n) < 0) { gm->faults++; return 0; }
    gm->fallback_writes++;
    memcpy(gm->buf + (va - gm->base), src, (size_t)n);
    return 1;
}

/* Exact mirror of xnative_run.m's fast_v_memcpy / fast_v_memset / fast_v_memcmp */
static uint64_t t_fast_memcpy(uint64_t dst, uint64_t src, uint64_t n, void *user, cpu_ctx *ctx) {
    (void)ctx;
    if (!n) return dst;
    GuardMem *gm = user;
    if (n <= 4096 && gm_try_move(gm, dst, src, n)) return dst;
    char buf[16384];
    int back = dst > src && dst - src < n;
    for (uint64_t at = 0, k; at < n; at += k) {
        k = n - at > sizeof buf ? sizeof buf : n - at;
        uint64_t o = back ? n - at - k : at;
        if (!gm_host_read(gm, src + o, buf, k) || !gm_host_write(gm, dst + o, buf, k)) return dst;
    }
    return dst;
}

static uint64_t t_fast_memset(uint64_t dst, uint64_t val_u64, uint64_t n, void *user, cpu_ctx *ctx) {
    (void)ctx;
    if (!n) return dst;
    GuardMem *gm = user;
    uint8_t v = (uint8_t)val_u64;
    if (n <= 4096 && gm_try_fill(gm, dst, v, n)) return dst;
    for (uint64_t at = 0, k; at < n; at += k) {
        uint64_t va = dst + at;
        uint64_t page_rem = 65536u - (va & 65535u);
        k = n - at;
        if (k > page_rem) k = page_rem;
        if (k > 4096) k = 4096;
        if (gm_try_fill(gm, va, v, k)) continue;
        uint64_t part_rem = 16384ull - (va & 16383ull); /* HP (16 KiB): never straddle 2 coherence parts */
        uint64_t big = n - at;
        if (big > part_rem) big = part_rem;
        if (gm_has_guard(gm, va, big) < 0) { gm->faults++; return dst; }
        if (va / 16384ull != (va + big - 1) / 16384ull) gm->fallback_hp_straddles++;
        gm->fallback_writes++;
        memset(gm->buf + (va - gm->base), v, (size_t)big);
        k = big;
    }
    return dst;
}

static uint64_t t_fast_memcmp(uint64_t a, uint64_t b, uint64_t n, void *user, cpu_ctx *ctx) {
    (void)ctx;
    if (!n) return 0;
    GuardMem *gm = user;
    int r = 0;
    if (n <= 4096 && gm_try_cmp(gm, a, b, n, &r)) return r ? (uint32_t)(r < 0 ? -1 : 1) : 0u;
    for (uint64_t at = 0, k; at < n; at += k) {
        uint64_t va = a + at, vb = b + at;
        uint64_t ra = 65536u - (va & 65535u), rb = 65536u - (vb & 65535u);
        k = n - at;
        if (k > ra) k = ra;
        if (k > rb) k = rb;
        if (k > 4096) k = 4096;
        if (gm_try_cmp(gm, va, vb, k, &r)) { if (r) return (uint32_t)(r < 0 ? -1 : 1); continue; }
        char xa[4096], xb[4096];
        if (!gm_host_read(gm, va, xa, k) || !gm_host_read(gm, vb, xb, k)) return (uint32_t)-1;
        r = memcmp(xa, xb, (size_t)k);
        if (r) return (uint32_t)(r < 0 ? -1 : 1);
    }
    return 0;
}

typedef struct {
    uint64_t seen_gpr[16];
    int called;
} Fast3SpillSpy;

static uint64_t t_fast3_spill_spy(uint64_t rcx, uint64_t rdx, uint64_t r8, void *user, cpu_ctx *ctx) {
    (void)rcx; (void)rdx; (void)r8;
    Fast3SpillSpy *spy = (Fast3SpillSpy *)user;
    memcpy(spy->seen_gpr, cpu_ctx_gpr(ctx), sizeof spy->seen_gpr);
    spy->called++;
    return 0xCAFEBABEull;
}

static void test_fast_mem_thunks(void) {
    cpu_aot *a = cpu_aot_create(&(cpu_config){ .tso = CPU_TSO_ELIDED, .tso_rcpc = true, .tso_split_vec = true }, NULL);
    CK(a != NULL, "create aot for fast mem");

    size_t code_sz = 1u << 20;
    uint8_t *code_arena = mmap(NULL, code_sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    CK(code_arena != MAP_FAILED, "mmap code_arena");
    uint8_t *code = code_arena + 0x1000;
    uint64_t stk_top = (uint64_t)(uintptr_t)(code_arena + code_sz - 0x1000);
    static const uint8_t call_rax[] = { 0x48, 0x83, 0xEC, 0x28, 0xFF, 0xD0, 0x48, 0x83, 0xC4, 0x28, 0xC3 };
    memcpy(code, call_rax, sizeof call_rax);
    CK(cpu_aot_add_code(a, (uint64_t)(uintptr_t)code, 0x1000, 0, NULL, 0) == CPU_OK, "add_code");

    size_t mem_sz = 16u * 65536u; /* 1 MiB (16 x 64 KiB pages) */
    uint8_t *backing = calloc(1, mem_sz);
    uint8_t *ref = calloc(1, mem_sz);
    GuardMem gm = { .buf = backing, .base = 0x8000000000ull, .size = mem_sz };
    /* Mark page 5 (offset 5*65536) as a guarded GPU coherence page. */
    gm.guard_page[5] = 1;

    uint64_t va_memcpy  = 0x7200000010ull;
    uint64_t va_memmove = 0x7200000020ull;
    uint64_t va_memset  = 0x7200000030ull;
    uint64_t va_memcmp  = 0x7200000040ull;
    CK(cpu_aot_add_thunk_fast3(a, va_memcpy,  t_fast_memcpy, &gm) == CPU_OK, "add fast3 memcpy");
    CK(cpu_aot_add_thunk_fast3(a, va_memmove, t_fast_memcpy, &gm) == CPU_OK, "add fast3 memmove");
    CK(cpu_aot_add_thunk_fast3(a, va_memset,  t_fast_memset, &gm) == CPU_OK, "add fast3 memset");
    CK(cpu_aot_add_thunk_fast3(a, va_memcmp,  t_fast_memcmp, &gm) == CPU_OK, "add fast3 memcmp");

    cpu_ctx *c = cpu_ctx_create(a);
    uint64_t *g = cpu_ctx_gpr(c);
    cpu_error err;

    /* 2a. Sweep sizes: 0, 1, 7, 15, 16, 64, 255, 4095, 4096, 4097, 16384, 65536, 70000 + unaligned + page crossing */
    const size_t sizes[] = { 0, 1, 7, 15, 16, 64, 255, 4095, 4096, 4097, 16384, 65536, 70000 };
    const size_t aligns[] = { 0, 1, 3, 7, 13 };
    for (size_t si = 0; si < sizeof sizes / sizeof *sizes; si++) {
        size_t sz = sizes[si];
        size_t off_s = 65536u + aligns[si % 5];         /* page 1 (normal) */
        size_t off_d = 3u * 65536u + aligns[(si + 2) % 5]; /* page 3 (normal) */
        for (size_t j = 0; j < sz; j++) backing[off_s + j] = ref[off_s + j] = (uint8_t)((j * 131u + si * 17u + 1u) & 0xffu);
        /* memset dst to 0xA5 first */
        memset(ref + off_d, 0xA5, sz);
        g[CPU_RCX] = gm.base + off_d; g[CPU_RDX] = 0xA5; g[CPU_R8] = sz;
        g[CPU_RAX] = va_memset; g[CPU_RSP] = stk_top;
        CK(cpu_call(c, (uint64_t)(uintptr_t)code, &err) == CPU_OK, "memset sz=%zu: %s", sz, err.msg);
        CK(g[CPU_RAX] == gm.base + off_d, "memset returns dst");
        CK(memcmp(backing + off_d, ref + off_d, sz) == 0, "memset sz=%zu data match", sz);

        /* memcpy src -> dst */
        memcpy(ref + off_d, ref + off_s, sz);
        g[CPU_RCX] = gm.base + off_d; g[CPU_RDX] = gm.base + off_s; g[CPU_R8] = sz;
        g[CPU_RAX] = va_memcpy; g[CPU_RSP] = stk_top;
        CK(cpu_call(c, (uint64_t)(uintptr_t)code, &err) == CPU_OK, "memcpy sz=%zu: %s", sz, err.msg);
        CK(g[CPU_RAX] == gm.base + off_d, "memcpy returns dst");
        CK(memcmp(backing + off_d, ref + off_d, sz) == 0, "memcpy sz=%zu data match", sz);

        /* memcmp equal */
        g[CPU_RCX] = gm.base + off_d; g[CPU_RDX] = gm.base + off_s; g[CPU_R8] = sz;
        g[CPU_RAX] = va_memcmp; g[CPU_RSP] = stk_top;
        CK(cpu_call(c, (uint64_t)(uintptr_t)code, &err) == CPU_OK, "memcmp eq sz=%zu", sz);
        CK((int32_t)g[CPU_RAX] == 0, "memcmp eq sz=%zu got %d", sz, (int32_t)g[CPU_RAX]);

        if (sz > 0) {
            /* memcmp diff at last byte */
            backing[off_d + sz - 1] ^= 0x01u;
            int want_cmp = memcmp(backing + off_d, backing + off_s, sz);
            g[CPU_RCX] = gm.base + off_d; g[CPU_RDX] = gm.base + off_s; g[CPU_R8] = sz;
            g[CPU_RAX] = va_memcmp; g[CPU_RSP] = stk_top;
            CK(cpu_call(c, (uint64_t)(uintptr_t)code, &err) == CPU_OK, "memcmp ne sz=%zu", sz);
            int32_t got_cmp = (int32_t)g[CPU_RAX];
            CK((got_cmp < 0 && want_cmp < 0) || (got_cmp > 0 && want_cmp > 0),
               "memcmp ne sz=%zu got %d want %d", sz, got_cmp, want_cmp);
            backing[off_d + sz - 1] ^= 0x01u;
        }
    }

    /* 2b. Overlapping memmove: forward (dst < src) AND backward (dst > src), small (<=4K) AND large (>4K). */
    const size_t ov_sizes[] = { 17, 512, 4096, 12000, 70000 };
    for (size_t oi = 0; oi < sizeof ov_sizes / sizeof *ov_sizes; oi++) {
        size_t sz = ov_sizes[oi];
        size_t base_off = 7u * 65536u + 19;
        for (size_t j = 0; j < sz + 64; j++) backing[base_off + j] = ref[base_off + j] = (uint8_t)((j * 37u + 5u) & 0xffu);
        /* Backward overlap: dst = src + 13 */
        memmove(ref + base_off + 13, ref + base_off, sz);
        g[CPU_RCX] = gm.base + base_off + 13; g[CPU_RDX] = gm.base + base_off; g[CPU_R8] = sz;
        g[CPU_RAX] = va_memmove; g[CPU_RSP] = stk_top;
        CK(cpu_call(c, (uint64_t)(uintptr_t)code, &err) == CPU_OK, "memmove bwd sz=%zu", sz);
        CK(memcmp(backing + base_off, ref + base_off, sz + 64) == 0, "memmove bwd sz=%zu exact", sz);
        /* Forward overlap: dst = src - 11 */
        memmove(ref + base_off + 2, ref + base_off + 13, sz);
        g[CPU_RCX] = gm.base + base_off + 2; g[CPU_RDX] = gm.base + base_off + 13; g[CPU_R8] = sz;
        g[CPU_RAX] = va_memmove; g[CPU_RSP] = stk_top;
        CK(cpu_call(c, (uint64_t)(uintptr_t)code, &err) == CPU_OK, "memmove fwd sz=%zu", sz);
        CK(memcmp(backing + base_off, ref + base_off, sz + 64) == 0, "memmove fwd sz=%zu exact", sz);
    }

    /* 2c. Guarded coherence page (page 5): try_fill / try_move / try_cmp must refuse and fall back cleanly. */
    uint64_t pre_ref_fill = gm.try_fill_refusals, pre_fb_w = gm.fallback_writes;
    uint64_t g_off = 5u * 65536u + 32;
    memset(ref + g_off, 0x5C, 256);
    g[CPU_RCX] = gm.base + g_off; g[CPU_RDX] = 0x5C; g[CPU_R8] = 256;
    g[CPU_RAX] = va_memset; g[CPU_RSP] = stk_top;
    CK(cpu_call(c, (uint64_t)(uintptr_t)code, &err) == CPU_OK, "guarded memset");
    CK(gm.try_fill_refusals > pre_ref_fill && gm.fallback_writes > pre_fb_w,
       "guarded page refused try_fill and fell back cleanly");
    CK(memcmp(backing + g_off, ref + g_off, 256) == 0, "guarded memset contents exact");

    // A protected memset across Part 0 and Part 1 (+0x1000, len 0x5200): must be split at the 16 KiB host page (2 fallback writes, none across it).
    uint64_t pre_fb_w2 = gm.fallback_writes;
    uint64_t g_straddle = 5u * 65536u + 0x1000u;
    memset(ref + g_straddle, 0x6D, 0x5200u);
    g[CPU_RCX] = gm.base + g_straddle; g[CPU_RDX] = 0x6D; g[CPU_R8] = 0x5200u;
    g[CPU_RAX] = va_memset; g[CPU_RSP] = stk_top;
    CK(cpu_call(c, (uint64_t)(uintptr_t)code, &err) == CPU_OK, "guarded straddle memset");
    CK(gm.fallback_writes == pre_fb_w2 + 2, "guarded Part 0+1 memset split into 2 HP chunks (got %llu)",
       (unsigned long long)(gm.fallback_writes - pre_fb_w2));
    CK(gm.fallback_hp_straddles == 0, "guarded memset zero 16KiB HP straddles (got %llu)",
       (unsigned long long)gm.fallback_hp_straddles);
    CK(memcmp(backing + g_straddle, ref + g_straddle, 0x5200u) == 0, "guarded straddle memset contents exact");

    uint64_t pre_ref_mv = gm.try_move_refusals, pre_fb_r = gm.fallback_reads;
    memcpy(ref + 65536u + 32, ref + g_off, 256);
    g[CPU_RCX] = gm.base + 65536u + 32; g[CPU_RDX] = gm.base + g_off; g[CPU_R8] = 256;
    g[CPU_RAX] = va_memcpy; g[CPU_RSP] = stk_top;
    CK(cpu_call(c, (uint64_t)(uintptr_t)code, &err) == CPU_OK, "guarded memcpy");
    CK(gm.try_move_refusals > pre_ref_mv && gm.fallback_reads > pre_fb_r,
       "guarded page refused try_move and fell back cleanly");
    CK(memcmp(backing + 65536u + 32, ref + 65536u + 32, 256) == 0, "guarded memcpy contents exact");

    /* 2d. ABI preservation across CPU_THUNK_FAST3 (nonvolatile GPRs + XMM6..XMM15 + RSP) */
    static const int nv_gpr[8] = { CPU_RBX, CPU_RBP, CPU_RSI, CPU_RDI, CPU_R12, CPU_R13, CPU_R14, CPU_R15 };
    for (int i = 0; i < 8; i++) g[nv_gpr[i]] = 0xABCD000000000000ull + (uint64_t)i * 0x999ull;
    for (int i = 0; i < 10; i++) {
        cpu_ymm y = { .u64 = { 0xFE00000000000000ull + (uint64_t)i, 0xDC00000000000000ull + (uint64_t)i, 0, 0 } };
        cpu_ctx_set_ymm(c, (unsigned)(6 + i), &y);
    }
    g[CPU_RCX] = gm.base + 65536u; g[CPU_RDX] = 0x77; g[CPU_R8] = 128;
    g[CPU_RAX] = va_memset; g[CPU_RSP] = stk_top;
    CK(cpu_call(c, (uint64_t)(uintptr_t)code, &err) == CPU_OK, "fast3 abi");
    CK(g[CPU_RSP] == stk_top, "fast3 RSP preserved");
    for (int i = 0; i < 8; i++) CK(g[nv_gpr[i]] == 0xABCD000000000000ull + (uint64_t)i * 0x999ull, "fast3 nv gpr %d", i);
    for (int i = 0; i < 10; i++) {
        cpu_ymm got; cpu_ctx_get_ymm(c, (unsigned)(6 + i), &got);
        CK(got.u64[0] == 0xFE00000000000000ull + (uint64_t)i && got.u64[1] == 0xDC00000000000000ull + (uint64_t)i,
           "fast3 XMM%d preserved", 6 + i);
    }

    /* Verify cpu_ctx_xmm modifies XMM0..5 without disturbing YMM0..5 upper 128 bits or XMM6..15. */
    cpu_ymm y_init = { .u64 = { 1, 2, 0x1111222233334444ull, 0x5555666677778888ull } };
    cpu_ctx_set_ymm(c, 0, &y_init);
    uint64_t new_x0[2] = { 0xAAAAAAAABBBBBBBBull, 0xCCCCCCCCDDDDDDDDull };
    memcpy(cpu_ctx_xmm(c), new_x0, 16);
    cpu_ymm y_after; cpu_ctx_get_ymm(c, 0, &y_after);
    CK(y_after.u64[0] == new_x0[0] && y_after.u64[1] == new_x0[1] &&
       y_after.u64[2] == 0x1111222233334444ull && y_after.u64[3] == 0x5555666677778888ull,
       "cpu_ctx_xmm updates XMM0 low 128 without disturbing YMM0 high 128");

    CK(gm.try_move_hits > 0 && gm.try_fill_hits > 0 && gm.try_cmp_hits > 0 && gm.faults == 0,
       "fast mem hits: mv=%llu fill=%llu cmp=%llu faults=%llu",
       (unsigned long long)gm.try_move_hits, (unsigned long long)gm.try_fill_hits,
       (unsigned long long)gm.try_cmp_hits, (unsigned long long)gm.faults);

    // 2e. CPU_THUNK_FAST3 must write the guest's nonvolatile registers into ctx before it calls fast3, so that a stall dump or
    // GetThreadContext during a blocking memHostBegin sees the live values. fast_v_memcmp must not return 0 ("equal") on a memory fault.
    {
        uint64_t va_spy = 0x7200000050ull;
        Fast3SpillSpy spy = {0};
        CK(cpu_aot_add_thunk_fast3(a, va_spy, t_fast3_spill_spy, &spy) == CPU_OK, "add fast3 spy");
        // A guest stub that changes all 8 nonvolatile registers (and RSP) before it calls RAX, so ctx->gpr[] holds other values unless
        // CPU_THUNK_FAST3 writes nv[] first.
        static const uint8_t mutate_and_call[] = {
            0x48, 0x83, 0xEC, 0x28,             /* sub rsp, 0x28 */
            0x48, 0x83, 0xC3, 0x01,             /* add rbx, 1 */
            0x48, 0x83, 0xC5, 0x02,             /* add rbp, 2 */
            0x48, 0x83, 0xC6, 0x03,             /* add rsi, 3 */
            0x48, 0x83, 0xC7, 0x04,             /* add rdi, 4 */
            0x49, 0x83, 0xC4, 0x05,             /* add r12, 5 */
            0x49, 0x83, 0xC5, 0x06,             /* add r13, 6 */
            0x49, 0x83, 0xC6, 0x07,             /* add r14, 7 */
            0x49, 0x83, 0xC7, 0x08,             /* add r15, 8 */
            0xFF, 0xD0,                         /* call rax */
            0x48, 0x83, 0xC4, 0x28,             /* add rsp, 0x28 */
            0xC3                                /* ret */
        };
        uint8_t *code2 = code_arena + 0x2000;
        memcpy(code2, mutate_and_call, sizeof mutate_and_call);
        CK(cpu_aot_add_code(a, (uint64_t)(uintptr_t)code2, 0x1000, 0, NULL, 0) == CPU_OK, "add_code2");
        for (int i = 0; i < 8; i++) g[nv_gpr[i]] = 0x1111000000000000ull + (uint64_t)i * 0x100ull;
        g[CPU_RAX] = va_spy;
        g[CPU_RSP] = stk_top;
        CK(cpu_call(c, (uint64_t)(uintptr_t)code2, &err) == CPU_OK, "fast3 spill spy call: %s", err.msg);
        CK(spy.called == 1 && g[CPU_RAX] == 0xCAFEBABEull, "fast3 spy invoked");
        /* Inside fast3: RSP = stk_top - 8 (magic ret) - 0x28 (sub rsp) - 8 (call rax ret) = stk_top - 0x38 */
        CK(spy.seen_gpr[CPU_RSP] == stk_top - 0x38ull, "fast3 spilled live RSP=0x%llx want 0x%llx",
           (unsigned long long)spy.seen_gpr[CPU_RSP], (unsigned long long)(stk_top - 0x38ull));
        for (int i = 0; i < 8; i++) {
            uint64_t want = 0x1111000000000000ull + (uint64_t)i * 0x100ull + (uint64_t)(i + 1);
            CK(spy.seen_gpr[nv_gpr[i]] == want, "fast3 spilled live nv[%d]=0x%llx want 0x%llx",
               i, (unsigned long long)spy.seen_gpr[nv_gpr[i]], (unsigned long long)want);
        }

        /* fast_v_memcmp fault must return nonzero (never 0 / "equal") */
        uint64_t pre_faults = gm.faults;
        g[CPU_RCX] = gm.base + mem_sz + 0x1000ull; /* unmapped / OOB */
        g[CPU_RDX] = gm.base + 65536u;
        g[CPU_R8] = 64;
        g[CPU_RAX] = va_memcmp;
        g[CPU_RSP] = stk_top;
        CK(cpu_call(c, (uint64_t)(uintptr_t)code, &err) == CPU_OK, "memcmp fault a");
        CK(gm.faults == pre_faults + 1 && (int32_t)g[CPU_RAX] != 0,
           "memcmp fault on a returns nonzero (got %d)", (int32_t)g[CPU_RAX]);

        g[CPU_RCX] = gm.base + 65536u;
        g[CPU_RDX] = gm.base + mem_sz + 0x1000ull; /* unmapped / OOB */
        g[CPU_R8] = 64;
        g[CPU_RAX] = va_memcmp;
        g[CPU_RSP] = stk_top;
        CK(cpu_call(c, (uint64_t)(uintptr_t)code, &err) == CPU_OK, "memcmp fault b");
        CK(gm.faults == pre_faults + 2 && (int32_t)g[CPU_RAX] != 0,
           "memcmp fault on b returns nonzero (got %d)", (int32_t)g[CPU_RAX]);
    }

    cpu_ctx_destroy(c);
    cpu_aot_destroy(a);
    free(backing);
    free(ref);
    munmap(code_arena, code_sz);
}

/* 3. m30GlueInvokeIdx + try_fill toggle parity + LastError sync */

typedef struct {
    uint8_t *buf;
    uint64_t base;
    size_t size;
    uint64_t try_fill_calls;
} SimpleMem;

static int sm_reserve(void *ctx, uint64_t va, uint64_t bytes, uint64_t align, uint64_t lo, uint64_t hi, uint64_t *out) {
    SimpleMem *m = ctx; (void)align; (void)lo; (void)hi;
    static uint64_t cur = 0;
    if (!va) { va = m->base + cur; cur += (bytes + 65535ull) & ~65535ull; }
    if (va < m->base || va - m->base + bytes > m->size) return 1;
    *out = va;
    return 0;
}
static int sm_release(void *ctx, uint64_t va, uint64_t bytes) { (void)ctx; (void)va; (void)bytes; return 0; }
static int sm_commit(void *ctx, uint64_t va, uint64_t bytes, uint32_t r) { (void)ctx; (void)va; (void)bytes; (void)r; return 0; }
static int sm_protect(void *ctx, uint64_t va, uint64_t bytes, uint32_t r, uint32_t *old) {
    (void)ctx; (void)va; (void)bytes; (void)r; if (old) *old = OS_R | OS_W; return 0;
}
static void *sm_begin(void *ctx, uint64_t va, uint64_t n, uint32_t acc, uint64_t *bad) {
    SimpleMem *m = ctx; (void)acc;
    if (va < m->base || va - m->base + n > m->size) { if (bad) *bad = va; return NULL; }
    return m->buf + (va - m->base);
}
static void sm_end(void *ctx, uint64_t va, uint64_t n) { (void)ctx; (void)va; (void)n; }
static void sm_query(void *ctx, uint64_t va, OsMemInfo *i) {
    SimpleMem *m = ctx;
    *i = (OsMemInfo){ m->base, m->size, OS_R | OS_W, (va >= m->base && va < m->base + m->size) ? OS_COMMITTED : OS_FREE };
}
static int sm_try_fill(void *ctx, uint64_t dst, uint8_t val, uint64_t n) {
    SimpleMem *m = ctx;
    if (!n || n > 4096 || dst < m->base || dst - m->base + n > m->size) return 0;
    memset(m->buf + (dst - m->base), val, (size_t)n);
    m->try_fill_calls++;
    return 1;
}

static void test_m30_glue_fast_dispatch(void) {
    SimpleMem sm = { .buf = calloc(1, 4u << 20), .base = 0x8200000000ull, .size = 4u << 20 };
    OsMemOps mops = { &sm, sm_reserve, sm_release, sm_commit, sm_protect, sm_begin, sm_end, sm_query, NULL, NULL };
    OsSpace space = {0};
    osSpaceInit(&space, &mops);

    /* Test WITH try_fill vs without try_fill (toggle OFF parity) */
    for (int with_fill = 0; with_fill <= 1; with_fill++) {
        M30GlueConfig cfg;
        memset(&cfg, 0, sizeof cfg);
        cfg.mem = mops;
        cfg.space = &space;
        cfg.try_fill = with_fill ? sm_try_fill : NULL;
        cfg.assume_abi = 1;
        OsErr oe = OS_OK;
        M30Glue *glue = m30GlueCreate(&cfg, &oe);
        CK(glue != NULL && oe == OS_OK, "m30GlueCreate (with_fill=%d)", with_fill);

        uint64_t va_memset = 0, va_seterr = 0, va_geterr = 0;
        CK(m30GlueLookup(glue, "VCRUNTIME140.dll", "memset", 0, &va_memset, NULL, NULL) == OS_OK, "lookup memset");
        CK(m30GlueLookup(glue, "KERNEL32.dll", "SetLastError", 0, &va_seterr, NULL, NULL) == OS_OK, "lookup SetLastError");
        CK(m30GlueLookup(glue, "KERNEL32.dll", "GetLastError", 0, &va_geterr, NULL, NULL) == OS_OK, "lookup GetLastError");

        uint32_t idx_memset = (uint32_t)((va_memset - HOST_THUNK_VA) / HOST_STRIDE);
        uint32_t idx_seterr = (uint32_t)((va_seterr - HOST_THUNK_VA) / HOST_STRIDE);
        uint32_t idx_geterr = (uint32_t)((va_geterr - HOST_THUNK_VA) / HOST_STRIDE);

        uint64_t dst = sm.base + (2u << 20);
        memset(sm.buf + (2u << 20), 0x11, 512);
        HostRegs r;
        memset(&r, 0, sizeof r);
        r.gpr[OS_RCX] = dst; r.gpr[OS_RDX] = 0x5A; r.gpr[8] = 300;
        uint64_t prev_tf = sm.try_fill_calls;
        CK(m30GlueInvokeIdx(glue, idx_memset, &r) == HOST_RET, "m30GlueInvokeIdx memset");
        CK(r.gpr[OS_RAX] == dst, "memset returns dst");
        for (int j = 0; j < 300; j++) CK(sm.buf[(2u << 20) + j] == 0x5A, "memset byte %d", j);
        CK(sm.buf[(2u << 20) + 300] == 0x11, "memset did not overrun");
        if (with_fill) CK(sm.try_fill_calls == prev_tf + 1, "try_fill fast path used");
        else CK(sm.try_fill_calls == prev_tf, "toggle OFF skipped try_fill");

        /* Verify LastError sync across m30GlueInvokeIdx */
        memset(&r, 0, sizeof r); r.gpr[OS_RCX] = 0x1234u;
        CK(m30GlueInvokeIdx(glue, idx_seterr, &r) == HOST_RET, "SetLastError via Idx");
        memset(&r, 0, sizeof r);
        CK(m30GlueInvokeIdx(glue, idx_geterr, &r) == HOST_RET && r.gpr[OS_RAX] == 0x1234u,
           "GetLastError via Idx got 0x%llx", (unsigned long long)r.gpr[OS_RAX]);

        m30GlueDestroy(glue);
    }
    osSpaceDestroy(&space);
    free(sm.buf);
}

/* 4. Times: glue_thunk_trampoline against the direct maths and memory thunks */

static _Atomic uint64_t g_legacy_b_calls;
static _Atomic uint64_t g_legacy_e_calls;

typedef struct {
    M30Glue *glue;
    uint64_t va;
} LegacyGlueCtx;

/* glue_thunk_trampoline with the real m30GlueInvoke -> hostInvoke -> crt_ucrt/vcruntime. */
static void legacy_real_glue_trampoline(cpu_ctx *ctx, void *user) {
    LegacyGlueCtx *lg = user;
    atomic_fetch_add_explicit(&g_legacy_b_calls, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_legacy_e_calls, 1, memory_order_relaxed);
    HostRegs regs;
    memset(&regs, 0, sizeof regs);
    uint64_t *gpr = cpu_ctx_gpr(ctx);
    memcpy(regs.gpr, gpr, sizeof regs.gpr);
    regs.rip = lg->va;
    for (unsigned i = 0; i < 16; i++) {
        cpu_ymm y; cpu_ctx_get_ymm(ctx, i, &y);
        regs.xmm[i][0] = y.u64[0]; regs.xmm[i][1] = y.u64[1];
    }
    (void)m30GlueInvoke(lg->glue, lg->va, &regs);
    memcpy(gpr, regs.gpr, sizeof regs.gpr);
    for (unsigned i = 0; i < 16; i++) {
        cpu_ymm y; cpu_ctx_get_ymm(ctx, i, &y);
        y.u64[0] = regs.xmm[i][0]; y.u64[1] = regs.xmm[i][1];
        cpu_ctx_set_ymm(ctx, i, &y);
    }
}

typedef struct { uint8_t *buf; uint64_t base; } BenchMem;
static uint64_t bench_fast_memset(uint64_t dst, uint64_t val, uint64_t n, void *user, cpu_ctx *ctx) {
    (void)ctx;
    BenchMem *bm = user;
    memset(bm->buf + (dst - bm->base), (int)(val & 0xff), (size_t)n);
    return dst;
}

typedef struct {
    cpu_aot *a;
    uint64_t loop_rip, target_va, stk_top, dst_va;
    uint64_t iters;
} BenchThr;

static void *bench_worker(void *arg) {
    BenchThr *bt = arg;
    cpu_ctx *c = cpu_ctx_create(bt->a);
    uint64_t *g = cpu_ctx_gpr(c);
    g[CPU_RCX] = bt->iters;
    g[CPU_RDX] = bt->target_va;
    g[CPU_R8]  = bt->dst_va;
    g[CPU_RSP] = bt->stk_top;
    cpu_ymm y6 = { .f = { 1.25f, 0, 0, 0, 0, 0, 0, 0 } };
    cpu_ctx_set_ymm(c, 6, &y6);
    cpu_error e;
    cpu_status st = cpu_call(c, bt->loop_rip, &e);
    CK(st == CPU_OK, "bench worker: %s", e.msg);
    cpu_ctx_destroy(c);
    return NULL;
}

static void run_benchmarks(int neg_mode) {
    cpu_aot *a = cpu_aot_create(&(cpu_config){ .tso = CPU_TSO_ELIDED, .tso_rcpc = true, .tso_split_vec = true }, NULL);
    size_t arena_sz = 2u << 20;
    uint8_t *arena = mmap(NULL, arena_sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    uint8_t *code = arena + 0x1000;

    SimpleMem sm = { .buf = calloc(1, 4u << 20), .base = 0x8200000000ull, .size = 4u << 20 };
    OsMemOps mops = { &sm, sm_reserve, sm_release, sm_commit, sm_protect, sm_begin, sm_end, sm_query, NULL, NULL };
    OsSpace space = {0};
    osSpaceInit(&space, &mops);
    M30GlueConfig gcfg;
    memset(&gcfg, 0, sizeof gcfg);
    gcfg.mem = mops; gcfg.space = &space; gcfg.assume_abi = 1;
    OsErr oe = OS_OK;
    M30Glue *glue = m30GlueCreate(&gcfg, &oe);
    uint64_t real_exp2f_va = 0, real_memset_va = 0;
    m30GlueLookup(glue, "api-ms-win-crt-math-l1-1-0.dll", "exp2f", 0, &real_exp2f_va, NULL, NULL);
    m30GlueLookup(glue, "VCRUNTIME140.dll", "memset", 0, &real_memset_va, NULL, NULL);
    LegacyGlueCtx lg_math = { glue, real_exp2f_va };
    LegacyGlueCtx lg_mem  = { glue, real_memset_va };
    BenchMem bm = { .buf = sm.buf, .base = sm.base };

    /* Guest math loop:
     *   push rbx; push r12; sub rsp, 40
     *   mov rbx, rcx (iters); mov r12, rdx (thunk_va)
     * L: movaps xmm0, xmm6; call r12; dec rbx; jnz L
     *   add rsp, 40; pop r12; pop rbx; ret */
    static const uint8_t math_loop[] = {
        0x53, 0x41, 0x54, 0x48, 0x83, 0xEC, 0x28,
        0x48, 0x89, 0xCB, 0x49, 0x89, 0xD4,
        0x0F, 0x28, 0xC6,       /* movaps xmm0, xmm6 */
        0x41, 0xFF, 0xD4,       /* call r12 */
        0x48, 0xFF, 0xCB,       /* dec rbx */
        0x75, 0xF5,             /* jnz -11 */
        0x48, 0x83, 0xC4, 0x28, 0x41, 0x5C, 0x5B, 0xC3
    };
    /* Guest memset(r13, 0x5A, 64) loop:
     *   push rbx; push r12; push r13; sub rsp, 32
     *   mov rbx, rcx; mov r12, rdx; mov r13, r8
     * L: mov rcx, r13; mov edx, 0x5A; mov r8d, 64; call r12; dec rbx; jnz L
     *   add rsp, 32; pop r13; pop r12; pop rbx; ret */
    static const uint8_t mem_loop[] = {
        0x53, 0x41, 0x54, 0x41, 0x55, 0x48, 0x83, 0xEC, 0x20,
        0x48, 0x89, 0xCB, 0x49, 0x89, 0xD4, 0x4D, 0x89, 0xC5,
        0x4C, 0x89, 0xE9,                   /* mov rcx, r13 */
        0xBA, 0x5A, 0x00, 0x00, 0x00,       /* mov edx, 0x5A */
        0x41, 0xB8, 0x40, 0x00, 0x00, 0x00, /* mov r8d, 64 */
        0x41, 0xFF, 0xD4,                   /* call r12 */
        0x48, 0xFF, 0xCB,                   /* dec rbx */
        0x75, 0xEA,                         /* jnz -22 */
        0x48, 0x83, 0xC4, 0x20, 0x41, 0x5D, 0x41, 0x5C, 0x5B, 0xC3
    };
    memcpy(code, math_loop, sizeof math_loop);
    uint8_t *code_mem = code + 0x100;
    memcpy(code_mem, mem_loop, sizeof mem_loop);
    cpu_aot_add_code(a, (uint64_t)(uintptr_t)code, 0x1000, 0, NULL, 0);

    uint64_t va_leg_math  = 0x7300000010ull;
    uint64_t va_fast_math = 0x7300000020ull;
    uint64_t va_leg_mem   = 0x7300000030ull;
    uint64_t va_fast_mem  = 0x7300000040ull;
    cpu_aot_add_thunk2(a, va_leg_math, legacy_real_glue_trampoline, &lg_math);
    cpu_aot_add_thunk_f1(a, va_fast_math, exp2f);
    cpu_aot_add_thunk2(a, va_leg_mem, legacy_real_glue_trampoline, &lg_mem);
    cpu_aot_add_thunk_fast3(a, va_fast_mem, bench_fast_memset, &bm);

    const uint64_t N = 500000;
    cpu_ctx *c = cpu_ctx_create(a);
    uint64_t *g = cpu_ctx_gpr(c);
    uint64_t stk0 = (uint64_t)(uintptr_t)(arena + 0x80000);
    uint64_t dst_va = sm.base + (2u << 20);
    cpu_ymm y6 = { .f = { 1.25f, 0, 0, 0, 0, 0, 0, 0 } };
    cpu_ctx_set_ymm(c, 6, &y6);
    cpu_error e;

    /* Warmup */
    g[CPU_RCX] = 1000; g[CPU_RDX] = va_leg_math; g[CPU_RSP] = stk0; cpu_call(c, (uint64_t)(uintptr_t)code, &e);
    g[CPU_RCX] = 1000; g[CPU_RDX] = va_fast_math; g[CPU_RSP] = stk0; cpu_call(c, (uint64_t)(uintptr_t)code, &e);
    g[CPU_RCX] = 1000; g[CPU_RDX] = va_leg_mem; g[CPU_R8] = dst_va; g[CPU_RSP] = stk0; cpu_call(c, (uint64_t)(uintptr_t)code_mem, &e);
    g[CPU_RCX] = 1000; g[CPU_RDX] = va_fast_mem; g[CPU_R8] = dst_va; g[CPU_RSP] = stk0; cpu_call(c, (uint64_t)(uintptr_t)code_mem, &e);

    uint64_t t0 = now_ns();
    g[CPU_RCX] = N; g[CPU_RDX] = va_leg_math; g[CPU_RSP] = stk0; cpu_call(c, (uint64_t)(uintptr_t)code, &e);
    double ns_leg_math_1t = (double)(now_ns() - t0) / (double)N;

    t0 = now_ns();
    g[CPU_RCX] = N; g[CPU_RDX] = va_fast_math; g[CPU_RSP] = stk0; cpu_call(c, (uint64_t)(uintptr_t)code, &e);
    double ns_fast_math_1t = (double)(now_ns() - t0) / (double)N;

    t0 = now_ns();
    g[CPU_RCX] = N; g[CPU_RDX] = va_leg_mem; g[CPU_R8] = dst_va; g[CPU_RSP] = stk0; cpu_call(c, (uint64_t)(uintptr_t)code_mem, &e);
    double ns_leg_mem_1t = (double)(now_ns() - t0) / (double)N;

    t0 = now_ns();
    g[CPU_RCX] = N; g[CPU_RDX] = va_fast_mem; g[CPU_R8] = dst_va; g[CPU_RSP] = stk0; cpu_call(c, (uint64_t)(uintptr_t)code_mem, &e);
    double ns_fast_mem_1t = (double)(now_ns() - t0) / (double)N;

    /* maths on 4 threads at once (shows atomics moving between cores) */
    pthread_t th[4];
    BenchThr bt[4];
    t0 = now_ns();
    for (int i = 0; i < 4; i++) {
        bt[i] = (BenchThr){ a, (uint64_t)(uintptr_t)code, va_leg_math,
                            (uint64_t)(uintptr_t)(arena + 0x90000 + (size_t)i * 0x10000), dst_va + (uint64_t)i * 128, N };
        pthread_create(&th[i], NULL, bench_worker, &bt[i]);
    }
    for (int i = 0; i < 4; i++) pthread_join(th[i], NULL);
    double ns_leg_math_4t = (double)(now_ns() - t0) / (4.0 * (double)N);

    t0 = now_ns();
    for (int i = 0; i < 4; i++) {
        bt[i].target_va = va_fast_math;
        pthread_create(&th[i], NULL, bench_worker, &bt[i]);
    }
    for (int i = 0; i < 4; i++) pthread_join(th[i], NULL);
    double ns_fast_math_4t = (double)(now_ns() - t0) / (4.0 * (double)N);

    printf("=== FAST THUNK MICROBENCHMARKS (vs REAL m30GlueInvoke) ===\n");
    printf("  exp2f    (1T, %llu calls): legacy=%.2f ns/call -> fast_f1=%.2f ns/call (%.1fx faster)\n",
           (unsigned long long)N, ns_leg_math_1t, ns_fast_math_1t, ns_leg_math_1t / ns_fast_math_1t);
    printf("  exp2f    (4T, %llu/T):     legacy=%.2f ns/call -> fast_f1=%.2f ns/call (%.1fx faster, wall/call)\n",
           (unsigned long long)N, ns_leg_math_4t, ns_fast_math_4t, ns_leg_math_4t / ns_fast_math_4t);
    printf("  memset64 (1T, %llu):       legacy=%.2f ns/call -> fast3=%.2f ns/call (%.1fx faster)\n",
           (unsigned long long)N, ns_leg_mem_1t, ns_fast_mem_1t, ns_leg_mem_1t / ns_fast_mem_1t);

    if (neg_mode) {
        if (ns_leg_math_1t > ns_fast_math_1t * 2.0 && ns_leg_mem_1t > ns_fast_mem_1t * 5.0) {
            printf("test_fast_thunks --neg: NEG CONTROL CONFIRMED LEGACY OVERHEAD (%.1fx math, %.1fx mem)\n",
                   ns_leg_math_1t / ns_fast_math_1t, ns_leg_mem_1t / ns_fast_mem_1t);
            cpu_ctx_destroy(c); m30GlueDestroy(glue); osSpaceDestroy(&space); free(sm.buf);
            cpu_aot_destroy(a); munmap(arena, arena_sz);
            exit(1);
        }
        fprintf(stderr, "FAIL: neg control did not detect expected legacy overhead\n");
        cpu_ctx_destroy(c); m30GlueDestroy(glue); osSpaceDestroy(&space); free(sm.buf);
        cpu_aot_destroy(a); munmap(arena, arena_sz);
        exit(0);
    }

    CK(ns_fast_math_1t < ns_leg_math_1t, "fast_f1 faster than legacy (1T)");
    CK(ns_fast_math_4t < ns_leg_math_4t, "fast_f1 faster than legacy (4T)");
    CK(ns_fast_mem_1t < ns_leg_mem_1t, "fast3 memset faster than legacy (1T)");

    cpu_ctx_destroy(c);
    m30GlueDestroy(glue);
    osSpaceDestroy(&space);
    free(sm.buf);
    cpu_aot_destroy(a);
    munmap(arena, arena_sz);
}

int main(int argc, char **argv) {
    int neg = 0, no_bench = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--neg") == 0) neg = 1;
        if (strcmp(argv[i], "--no-bench") == 0) no_bench = 1;
    }
    if (neg) {
        run_benchmarks(1);
        return 0;
    }
    test_fast_math_thunks(false);
    test_fast_math_thunks(true);
    test_fast_mem_thunks();
    test_m30_glue_fast_dispatch();
    if (!no_bench) run_benchmarks(0);
    printf("FAST_THUNKS: %d passed, %d failed\n", g_ok, g_fail);
    return g_fail ? 1 : 0;
}
