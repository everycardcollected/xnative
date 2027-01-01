/* Targeted bit-exactness unit tests + microbenchmarks for CPU AOT hot-path optimizations. */
#define _DARWIN_C_SOURCE
#include "cpu_aot.h"
#include "os_pe.h"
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
    else { g_fail++; printf("FAIL [%s:%d]: ", __func__, __LINE__); printf(__VA_ARGS__); printf("\n"); } \
} while (0)

static uint64_t now_ns(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

#define ARENA ((uint8_t *)0x9100000000ull)
#define ARENA_SZ (64u << 20)
#define DATA  (ARENA + (16u << 20))
#define STK(t) ((uint64_t)(ARENA + ARENA_SZ - 65536ull * (unsigned)(2 + 4 * (t))))

static void arena_init(void) {
    if (mmap(ARENA, ARENA_SZ, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) != ARENA) {
        perror("mmap arena");
        exit(2);
    }
}

/* 1. Bit-exactness: FMA3, BLENDVPS, PBLENDW, RIP-rel, large offsets, flags, RDTSC, aligned-stack TSO */

static void test_vec_bitexact(void) {
    cpu_aot *a = cpu_aot_create(&(cpu_config){ .tso = CPU_TSO_ELIDED, .tso_rcpc = true, .tso_split_vec = true }, NULL);
    CK(a != NULL, "create");
    uint8_t *code = ARENA + 0x1000;
    uint8_t *p = code;

    /* fn0: FMA3 edge cases (vfmadd231ps self-alias xmm0,xmm0,xmm1; vfmsub231ps xmm2,xmm3,xmm4;
     * vfmadd213ps xmm5,xmm6,[rcx]; vfnmadd231ps ymm0,ymm0,ymm1) + upper-128 zeroing check */
    uint8_t *fn_fma_self = p;
    /* C4 E2 71 B8 C1: vfmadd231ps xmm0, xmm1, xmm1  (z=xmm0, x=xmm1, y=xmm1) */
    /* C4 E2 79 B8 C1: vfmadd231ps xmm0, xmm0, xmm1  (z=xmm0, x=xmm0, y=xmm1: self-alias) */
    memcpy(p, "\xC4\xE2\x79\xB8\xC1\xC3", 6); p += 6;

    uint8_t *fn_fmsub = p;
    /* C4 E2 61 BA D4: vfmsub231ps xmm2, xmm3, xmm4 (xmm2 = xmm3*xmm4 - xmm2) */
    memcpy(p, "\xC4\xE2\x61\xBA\xD4\xC3", 6); p += 6;

    uint8_t *fn_fma213_mem = p;
    /* C4 E2 49 A8 01: vfmadd213ps xmm0, xmm6, [rcx] (xmm0 = xmm6*xmm0 + [rcx]) */
    memcpy(p, "\xC4\xE2\x49\xA8\x01\xC3", 6); p += 6;

    uint8_t *fn_fma231_ymm_self = p;
    /* C4 E2 7D B8 C1: vfmadd231ps ymm0, ymm0, ymm1 (256-bit self-alias) */
    memcpy(p, "\xC4\xE2\x7D\xB8\xC1\xC3", 6); p += 6;

    uint8_t *fn_vblendvps = p;
    /* C4 E3 71 4A C2 30: vblendvps xmm0, xmm1, xmm2, xmm3 (d!=a, d!=b) */
    /* C4 E3 75 4A C2 30: vblendvps ymm0, ymm1, ymm2, ymm3 */
    memcpy(p, "\xC4\xE3\x71\x4A\xC2\x30\xC3", 7); p += 7;
    uint8_t *fn_vblendvps_ymm = p;
    memcpy(p, "\xC4\xE3\x75\x4A\xC2\x30\xC3", 7); p += 7;

    /* Test all special pblendw imm8 patterns: 0x00, 0xFF, 0x01, 0x0F, 0x33, 0x55, 0xAA, 0xC3 (VEX vpblendw xmm0, xmm1, xmm2, imm8) */
    static const uint8_t pb_masks[8] = { 0x00, 0xFF, 0x01, 0x0F, 0x33, 0x55, 0xAA, 0xC3 };
    uint8_t *fn_pb[8];
    for (int i = 0; i < 8; i++) {
        fn_pb[i] = p;
        /* C4 E3 71 0E C2 imm8: vpblendw xmm0, xmm1, xmm2, imm8; ret */
        uint8_t ins[7] = { 0xC4, 0xE3, 0x71, 0x0E, 0xC2, pb_masks[i], 0xC3 };
        memcpy(p, ins, 7); p += 7;
    }
    /* Non-VEX pblendw xmm0, xmm1, 0x55 (aliasing d == a) */
    uint8_t *fn_pb_sse = p;
    memcpy(p, "\x66\x0F\x3A\x0E\xC1\x55\xC3", 7); p += 7;

    cpu_aot_add_code(a, (uint64_t)code, (size_t)(p - code), 0, NULL, 0);
    cpu_ctx *c = cpu_ctx_create(a);
    uint64_t *g = cpu_ctx_gpr(c);
    cpu_error e;

    /* 1a. vfmadd231ps xmm0, xmm0, xmm1 (including NaN, -0.0, denorm, normal) + upper-128 zeroing */
    cpu_ymm y0 = { .f = { 1.5f, -0.0f, 3.25f, NAN, 99.0f, 88.0f, 77.0f, 66.0f } };
    cpu_ymm y1 = { .f = { 2.0f, -0.0f, -4.0f, 2.0f, 1.0f, 2.0f, 3.0f, 4.0f } };
    cpu_ctx_set_ymm(c, 0, &y0); cpu_ctx_set_ymm(c, 1, &y1);
    g[CPU_RSP] = STK(0);
    CK(cpu_call(c, (uint64_t)fn_fma_self, &e) == CPU_OK, "fma self: %s", e.msg);
    cpu_ymm out; cpu_ctx_get_ymm(c, 0, &out);
    CK(out.f[0] == fmaf(1.5f, 2.0f, 1.5f), "fma self lane 0: %g", out.f[0]);
    CK(out.u32[1] == 0x00000000u /* (-0)*(-0) + (-0) = +0.0 */, "fma self lane 1: %08x", out.u32[1]);
    CK(out.f[2] == fmaf(3.25f, -4.0f, 3.25f), "fma self lane 2: %g", out.f[2]);
    CK(isnan(out.f[3]), "fma self lane 3 NaN");
    CK(out.u64[2] == 0 && out.u64[3] == 0, "fma self VEX128 zeroes upper 128 bits");

    /* 1b. vfmsub231ps xmm2, xmm3, xmm4 */
    cpu_ymm y2 = { .f = { 10.0f, -5.0f, 0.5f, 2.0f, 1, 2, 3, 4 } };
    cpu_ymm y3 = { .f = { 3.0f, 2.0f, 4.0f, -1.0f, 0, 0, 0, 0 } };
    cpu_ymm y4 = { .f = { 4.0f, -3.0f, 0.25f, 7.0f, 0, 0, 0, 0 } };
    cpu_ctx_set_ymm(c, 2, &y2); cpu_ctx_set_ymm(c, 3, &y3); cpu_ctx_set_ymm(c, 4, &y4);
    g[CPU_RSP] = STK(0);
    CK(cpu_call(c, (uint64_t)fn_fmsub, &e) == CPU_OK, "fmsub: %s", e.msg);
    cpu_ctx_get_ymm(c, 2, &out);
    for (int i = 0; i < 4; i++) CK(out.f[i] == fmaf(y3.f[i], y4.f[i], -y2.f[i]), "fmsub lane %d: %g vs %g", i, out.f[i], fmaf(y3.f[i], y4.f[i], -y2.f[i]));
    CK(out.u64[2] == 0 && out.u64[3] == 0, "fmsub VEX128 zeroes upper 128");

    /* 1c. vfmadd213ps xmm0, xmm6, [rcx] */
    float memv[4] = { 100.0f, -200.0f, 0.125f, 42.0f };
    memcpy(DATA, memv, 16);
    cpu_ymm y5 = { .f = { 2.0f, 3.0f, 4.0f, 5.0f, 9, 9, 9, 9 } };
    cpu_ymm y6 = { .f = { 10.0f, -10.0f, 0.5f, 2.0f, 0, 0, 0, 0 } };
    cpu_ctx_set_ymm(c, 0, &y5); cpu_ctx_set_ymm(c, 6, &y6);
    g[CPU_RCX] = (uint64_t)DATA; g[CPU_RSP] = STK(0);
    CK(cpu_call(c, (uint64_t)fn_fma213_mem, &e) == CPU_OK, "fma213 mem: %s", e.msg);
    cpu_ctx_get_ymm(c, 0, &out);
    for (int i = 0; i < 4; i++) CK(out.f[i] == fmaf(y6.f[i], y5.f[i], memv[i]), "fma213 lane %d", i);
    CK(out.u64[2] == 0 && out.u64[3] == 0, "fma213 VEX128 zeroes upper 128");

    /* 1d. vfmadd231ps ymm0, ymm0, ymm1 (256-bit) */
    cpu_ymm ya = { .f = { 1, 2, 3, 4, 5, 6, 7, 8 } };
    cpu_ymm yb = { .f = { 2, -2, 0.5f, 3, -1, 4, 0.25f, 10 } };
    cpu_ctx_set_ymm(c, 0, &ya); cpu_ctx_set_ymm(c, 1, &yb);
    g[CPU_RSP] = STK(0);
    CK(cpu_call(c, (uint64_t)fn_fma231_ymm_self, &e) == CPU_OK, "fma231 ymm: %s", e.msg);
    cpu_ctx_get_ymm(c, 0, &out);
    for (int i = 0; i < 8; i++) CK(out.f[i] == fmaf(ya.f[i], yb.f[i], ya.f[i]), "fma231 ymm lane %d", i);

    /* 1e. vblendvps xmm + ymm */
    cpu_ymm bm = { .u32 = { 0x80000000u, 0x7fffffffu, 0x80000001u, 0x00000000u, 0x00000000u, 0xffffffffu, 0x7fffffffu, 0x80000000u } };
    cpu_ctx_set_ymm(c, 0, &y0); cpu_ctx_set_ymm(c, 1, &ya); cpu_ctx_set_ymm(c, 2, &yb); cpu_ctx_set_ymm(c, 3, &bm);
    g[CPU_RSP] = STK(0);
    CK(cpu_call(c, (uint64_t)fn_vblendvps, &e) == CPU_OK, "vblendvps xmm: %s", e.msg);
    cpu_ctx_get_ymm(c, 0, &out);
    for (int i = 0; i < 4; i++) CK(out.u32[i] == ((bm.u32[i] >> 31) ? yb.u32[i] : ya.u32[i]), "vblendvps xmm lane %d", i);
    CK(out.u64[2] == 0 && out.u64[3] == 0, "vblendvps xmm zeroes upper 128");

    cpu_ctx_set_ymm(c, 1, &ya); cpu_ctx_set_ymm(c, 2, &yb); cpu_ctx_set_ymm(c, 3, &bm);
    g[CPU_RSP] = STK(0);
    CK(cpu_call(c, (uint64_t)fn_vblendvps_ymm, &e) == CPU_OK, "vblendvps ymm: %s", e.msg);
    cpu_ctx_get_ymm(c, 0, &out);
    for (int i = 0; i < 8; i++) CK(out.u32[i] == ((bm.u32[i] >> 31) ? yb.u32[i] : ya.u32[i]), "vblendvps ymm lane %d", i);

    /* 1f. vpblendw all patterns + SSE pblendw */
    cpu_ymm pa, pb;
    for (int i = 0; i < 16; i++) { pa.u16[i] = (uint16_t)(0x1000 + i); pb.u16[i] = (uint16_t)(0x2000 + i); }
    for (int k = 0; k < 8; k++) {
        cpu_ctx_set_ymm(c, 0, &y0); cpu_ctx_set_ymm(c, 1, &pa); cpu_ctx_set_ymm(c, 2, &pb);
        g[CPU_RSP] = STK(0);
        CK(cpu_call(c, (uint64_t)fn_pb[k], &e) == CPU_OK, "vpblendw %02x: %s", pb_masks[k], e.msg);
        cpu_ctx_get_ymm(c, 0, &out);
        for (int i = 0; i < 8; i++) {
            uint16_t want = (pb_masks[k] >> i & 1) ? pb.u16[i] : pa.u16[i];
            CK(out.u16[i] == want, "vpblendw %02x lane %d: got %04x want %04x", pb_masks[k], i, out.u16[i], want);
        }
        CK(out.u64[2] == 0 && out.u64[3] == 0, "vpblendw zeroes upper 128");
    }
    cpu_ctx_set_ymm(c, 0, &pa); cpu_ctx_set_ymm(c, 1, &pb);
    g[CPU_RSP] = STK(0);
    CK(cpu_call(c, (uint64_t)fn_pb_sse, &e) == CPU_OK, "sse pblendw: %s", e.msg);
    cpu_ctx_get_ymm(c, 0, &out);
    for (int i = 0; i < 8; i++) CK(out.u16[i] == ((0x55 >> i & 1) ? pb.u16[i] : pa.u16[i]), "sse pblendw lane %d", i);
    CK(out.u64[2] == pa.u64[2] && out.u64[3] == pa.u64[3], "sse pblendw preserves upper 128");

    cpu_ctx_destroy(c);
    cpu_aot_destroy(a);
}

static void test_flags_and_riprel_and_offsets(void) {
    cpu_aot *a = cpu_aot_create(&(cpu_config){ .tso = CPU_TSO_ELIDED, .tso_rcpc = true, .tso_split_vec = true }, NULL);
    uint8_t *code = ARENA + 0x4000;
    uint8_t *p = code;

    /* 2a. Multi-block flag polarity test:
     *   test rcx, rcx        (FK_LOGIC: C=0, Z/S/O set)
     *   je L_zero            (FL_S still live at fallthrough, FL_C dead!)
     *   js L_neg             (uses FL_S)
     *   mov eax, 1; ret
     * L_neg: mov eax, 2; ret
     * L_zero: mov eax, 3; ret
     */
    uint8_t *fn_fl1 = p;
    memcpy(p, "\x48\x85\xC9"       /* test rcx, rcx */
              "\x74\x0E"           /* je +14 (L_zero) */
              "\x78\x06"           /* js +6  (L_neg) */
              "\xB8\x01\x00\x00\x00\xC3" /* mov eax, 1; ret */
              "\xB8\x02\x00\x00\x00\xC3" /* L_neg: mov eax, 2; ret */
              "\xB8\x03\x00\x00\x00\xC3",/* L_zero: mov eax, 3; ret */
              25); p += 25;

    /* 2b. Multi-block CF live across block boundary:
     *   add rcx, rdx         (FK_ADD: C=CF!)
     *   jz L_z               (FL_C live into both L_z and fallthrough!)
     *   jc L_c1              (must see exact CF!)
     *   mov eax, 10; ret
     * L_c1: mov eax, 11; ret
     * L_z:  jc L_zc1
     *   mov eax, 20; ret
     * L_zc1: mov eax, 21; ret
     */
    uint8_t *fn_fl2 = p;
    memcpy(p, "\x48\x01\xD1"       /* add rcx, rdx */
              "\x74\x0E"           /* jz +14 (L_z) */
              "\x72\x06"           /* jc +6  (L_c1) */
              "\xB8\x0A\x00\x00\x00\xC3" /* mov eax, 10; ret */
              "\xB8\x0B\x00\x00\x00\xC3" /* L_c1: mov eax, 11; ret */
              "\x72\x06"           /* L_z: jc +6 (L_zc1) */
              "\xB8\x14\x00\x00\x00\xC3" /* mov eax, 20; ret */
              "\xB8\x15\x00\x00\x00\xC3",/* L_zc1: mov eax, 21; ret */
              33); p += 33;

    /* 2c. Repeated RIP-relative loads + large struct offsets (>4096 bytes) + negative offsets */
    uint8_t *fn_riprel = p;
    uint64_t *rdata = (uint64_t *)(void *)(DATA + 0x10000);
    for (int i = 0; i < 8; i++) rdata[i] = 0x1000000000000000ull + (uint64_t)i * 0x11111111ull;
    rdata[512] = 0xCAFEBABE12345678ull; /* +4096 */
    rdata[515] = 0xDEADBEEF87654321ull; /* +4120 */
    /* mov rax, [rip+rdata[0]]; add rax, [rip+rdata[1]]; add rax, [rip+rdata[2]]; add rax, [rip+rdata[512]]; add rax, [rip+rdata[515]]; ret */
    static const int ridx[5] = { 0, 1, 2, 512, 515 };
    for (int i = 0; i < 5; i++) {
        p[0] = 0x48; p[1] = (i == 0) ? 0x8B : 0x03; p[2] = 0x05;
        int32_t disp = (int32_t)((uint8_t *)&rdata[ridx[i]] - (p + 7));
        memcpy(p + 3, &disp, 4);
        p += 7;
    }
    *p++ = 0xC3;

    /* 2d. Large struct offset loads/stores: [rcx + 0x1050], [rcx + 0x4010], [rcx - 0x1050] */
    uint8_t *fn_bigoff = p;
    /* mov rax, [rcx + 0x1050]; add rax, [rcx + 0x4010]; add rax, [rcx - 0x1050]; mov [rcx + 0x2080], rax; ret */
    memcpy(p, "\x48\x8B\x81\x50\x10\x00\x00"
              "\x48\x03\x81\x10\x40\x00\x00"
              "\x48\x03\x81\xB0\xEF\xFF\xFF"
              "\x48\x89\x81\x80\x20\x00\x00"
              "\xC3", 29); p += 29;

    /* 2e. RDTSC & RDTSCP monotonicity + frequency sanity */
    uint8_t *fn_rdtsc = p;
    /* rdtsc; shl rdx, 32; or rax, rdx; ret */
    memcpy(p, "\x0F\x31\x48\xC1\xE2\x20\x48\x09\xD0\xC3", 10); p += 10;
    uint8_t *fn_rdtscp = p;
    /* mov ecx, 0x9999; rdtscp; shl rdx, 32; or rax, rdx; ret */
    memcpy(p, "\xB9\x99\x99\x00\x00\x0F\x01\xF9\x48\xC1\xE2\x20\x48\x09\xD0\xC3", 16); p += 16;

    /* 2f. Stack-aligned AVX2 function (push rbp; mov rbp, rsp; and rsp, -32; sub rsp, 64; vmovaps [rsp], ymm0; vmovaps ymm1, [rsp]; mov rsp, rbp; pop rbp; ret) */
    uint8_t *fn_avx_stk = p;
    memcpy(p, "\x55"                           /* push rbp */
              "\x48\x89\xE5"                   /* mov rbp, rsp */
              "\x48\x83\xE4\xE0"               /* and rsp, -32 */
              "\x48\x83\xEC\x40"               /* sub rsp, 64 */
              "\xC5\xFC\x29\x04\x24"           /* vmovaps [rsp], ymm0 */
              "\xC5\xFC\x28\x0C\x24"           /* vmovaps ymm1, [rsp] */
              "\x48\x89\xEC"                   /* mov rsp, rbp */
              "\x5D"                           /* pop rbp */
              "\xC3", 27); p += 27;

    cpu_aot_add_code(a, (uint64_t)code, (size_t)(p - code), 0, NULL, 0);
    cpu_aot_add_rodata(a, (uint64_t)rdata, 8192);
    cpu_ctx *c = cpu_ctx_create(a);
    uint64_t *g = cpu_ctx_gpr(c);
    cpu_error e;

    /* Check 2a */
    g[CPU_RCX] = 5; g[CPU_RSP] = STK(0); CK(!cpu_call(c, (uint64_t)fn_fl1, &e) && g[CPU_RAX] == 1, "fl1 pos");
    g[CPU_RCX] = (uint64_t)-5; g[CPU_RSP] = STK(0); CK(!cpu_call(c, (uint64_t)fn_fl1, &e) && g[CPU_RAX] == 2, "fl1 neg");
    g[CPU_RCX] = 0; g[CPU_RSP] = STK(0); CK(!cpu_call(c, (uint64_t)fn_fl1, &e) && g[CPU_RAX] == 3, "fl1 zero");

    /* Check 2b */
    g[CPU_RCX] = 1; g[CPU_RDX] = 2; g[CPU_RSP] = STK(0); CK(!cpu_call(c, (uint64_t)fn_fl2, &e) && g[CPU_RAX] == 10, "fl2 nz nc");
    g[CPU_RCX] = ~0ull; g[CPU_RDX] = 5; g[CPU_RSP] = STK(0); CK(!cpu_call(c, (uint64_t)fn_fl2, &e) && g[CPU_RAX] == 11, "fl2 nz c");
    g[CPU_RCX] = 0; g[CPU_RDX] = 0; g[CPU_RSP] = STK(0); CK(!cpu_call(c, (uint64_t)fn_fl2, &e) && g[CPU_RAX] == 20, "fl2 z nc");
    g[CPU_RCX] = ~0ull; g[CPU_RDX] = 1; g[CPU_RSP] = STK(0); CK(!cpu_call(c, (uint64_t)fn_fl2, &e) && g[CPU_RAX] == 21, "fl2 z c");

    /* Check 2c */
    uint64_t want_rip = rdata[0] + rdata[1] + rdata[2] + rdata[512] + rdata[515];
    g[CPU_RSP] = STK(0);
    CK(!cpu_call(c, (uint64_t)fn_riprel, &e) && g[CPU_RAX] == want_rip, "riprel sum: got %llx want %llx", (unsigned long long)g[CPU_RAX], (unsigned long long)want_rip);

    /* Check 2d */
    uint8_t *base = DATA + 0x20000;
    uint64_t v1 = 0x1111222233334444ull, v2 = 0x5555666677778888ull, v3 = 0x0102030405060708ull, vout = 0;
    memcpy(base + 0x1050, &v1, 8);
    memcpy(base + 0x4010, &v2, 8);
    memcpy(base - 0x1050, &v3, 8);
    g[CPU_RCX] = (uint64_t)base; g[CPU_RSP] = STK(0);
    CK(!cpu_call(c, (uint64_t)fn_bigoff, &e) && g[CPU_RAX] == v1 + v2 + v3, "bigoff sum");
    memcpy(&vout, base + 0x2080, 8);
    CK(vout == v1 + v2 + v3, "bigoff store");

    /* Check 2e */
    g[CPU_RSP] = STK(0); CK(!cpu_call(c, (uint64_t)fn_rdtsc, &e), "rdtsc 1");
    uint64_t t1 = g[CPU_RAX];
    g[CPU_RSP] = STK(0); CK(!cpu_call(c, (uint64_t)fn_rdtscp, &e) && g[CPU_RCX] == 0, "rdtscp");
    uint64_t t2 = g[CPU_RAX];
    CK(t2 >= t1 && t1 > 0, "rdtsc monotonic: t1=%llu t2=%llu", (unsigned long long)t1, (unsigned long long)t2);

    /* Check 2f */
    cpu_ymm y0 = { .u64 = { 0x1111, 0x2222, 0x3333, 0x4444 } }, y1 = {0};
    cpu_ctx_set_ymm(c, 0, &y0); cpu_ctx_set_ymm(c, 1, &y1);
    g[CPU_RSP] = STK(0);
    CK(!cpu_call(c, (uint64_t)fn_avx_stk, &e), "avx aligned stack: %s", e.msg);
    cpu_ctx_get_ymm(c, 1, &y1);
    CK(memcmp(&y0, &y1, 32) == 0, "avx aligned stack roundtrip");

    cpu_ctx_destroy(c);
    cpu_aot_destroy(a);
}

/* 2. Microbenchmarks */

static void th_noop(cpu_ctx *c, void *u) {
    uint64_t *g = cpu_ctx_gpr(c);
    g[CPU_RAX] = (uint64_t)(uintptr_t)u + g[CPU_RDX] + g[CPU_R8];
}

typedef struct {
    cpu_aot *a;
    uint64_t entry;
    uint64_t tbl_va;
    uint64_t count;
    int tid;
    uint64_t want;
} MtArg;

static void *mt_indirect_worker(void *vp) {
    MtArg *m = vp;
    cpu_ctx *c = cpu_ctx_create(m->a);
    uint64_t *g = cpu_ctx_gpr(c);
    g[CPU_RCX] = m->tbl_va;
    g[CPU_RDX] = m->count;
    g[CPU_RSP] = STK(m->tid + 1);
    cpu_error e;
    cpu_status st = cpu_call(c, m->entry, &e);
    CK(st == CPU_OK && g[CPU_RAX] == m->want, "mt indirect tid=%d got=%llu want=%llu", m->tid, (unsigned long long)g[CPU_RAX], (unsigned long long)m->want);
    cpu_ctx_destroy(c);
    return NULL;
}

/* A function in several.pdata rows. The first piece sets something just before it leaves for `two`; may the translator leave that out?
 * Only when `two` is entered by a tail call. Every case runs under both rules, the one that calls every jump a tail call (XNATIVE_PIECE_TAIL=1) has to fail. */
typedef struct {
    const char *what;
    const char *one; uint32_t n1;   /* at 0x1000 */
    const char *two; uint32_t n2;   /* gap bytes behind it */
    uint32_t gap;
    uint8_t info;                   /* first byte of two's unwind data: 0x21 = chained to another row, 0x01 = a function of its own */
    bool foreign;                   /* chained to the function at 0x800, not to the one that jumps */
    bool leaf;                      /* two has no row */
    bool piece;                     /* what one sets last has to be there */
    uint64_t want, want_old;        /* rax with rcx = rdx = 5 (pieces only) */
} PieceCase;
#define PIECE_HI 0x1111222233334444ull
typedef struct { uint64_t rax, bytes, exits; } PieceRun;
static PieceRun piece_run(const PieceCase *k, bool old, uint64_t rdx) {
    uint8_t *m = ARENA;
    memset(m + 0x800, 0xCC, 0x1000);
    m[0x800] = 0xC3;
    const uint32_t at = 0x1000 + k->n1 + k->gap;
    memcpy(m + 0x1000, k->one, k->n1);
    memcpy(m + at, k->two, k->n2);
    uint32_t u[5] = { 0x01, k->info, 0x1000, 0x1000 + k->n1, 0x2000 };
    if (k->foreign) { u[2] = 0x800; u[3] = 0x801; }
    memcpy(m + 0x2000, u, sizeof u);
    const uint32_t pd[9] = { 0x800, 0x801, 0x2000, 0x1000, 0x1000 + k->n1, 0x2000, at, at + k->n2, 0x2004 };
    if (old) setenv("XNATIVE_PIECE_TAIL", "1", 1); else unsetenv("XNATIVE_PIECE_TAIL");
    cpu_aot *a = cpu_aot_create(&(cpu_config){ .tso = CPU_TSO_ELIDED, .tso_rcpc = true, .tso_split_vec = true }, NULL);
    unsetenv("XNATIVE_PIECE_TAIL");
    PieceRun r = { ~0ull, 0, 0 };
    CK(a != NULL, "pieces create");
    if (!a) return r;
    cpu_aot_add_code(a, (uint64_t)(m + 0x800), 0x1000, (uint64_t)m, pd, k->leaf ? 2 : 3);
    cpu_error e;
    cpu_stats st;
    CK(cpu_aot_compile(a, (uint64_t)(m + 0x1000), &e) == CPU_OK, "%s: %s", k->what, e.msg);
    cpu_aot_stats(a, &st);
    r.bytes = st.host_bytes; /* of the first piece alone */
    r.exits = st.piece_exits;
    CK(st.piece_tail == old, "%s: switch", k->what);
    cpu_ctx *c = cpu_ctx_create(a);
    uint64_t *g = cpu_ctx_gpr(c);
    cpu_ymm y1 = { .u64 = { 1, 2, 3, 4 } }, y6 = { .u64 = { 5, 6, PIECE_HI, 7 } };
    cpu_ctx_set_ymm(c, 1, &y1); cpu_ctx_set_ymm(c, 6, &y6);
    g[CPU_RCX] = 5; g[CPU_RDX] = rdx; g[CPU_RSP] = STK(0);
    CK(cpu_call(c, (uint64_t)(m + 0x1000), &e) == CPU_OK, "%s: %s", k->what, e.msg);
    r.rax = g[CPU_RAX];
    cpu_ctx_destroy(c);
    cpu_aot_destroy(a);
    return r;
}
static void test_pieces(void) {
/* test rcx, rcx; jne +1; ret; cmp rcx, rdx: the TEST says "not zero", so a lost CMP shows */
#define P_CMP "\x48\x85\xC9\x75\x01\xC3\x48\x39\xD1"
#define P_SETE "\x0F\x94\xC0\x0F\xB6\xC0\xC3"                             /* sete al; movzx eax, al; ret */
#define P_HI "\xC4\xE3\x7D\x19\xF0\x01\xC4\xE1\xF9\x7E\xC0\xC3"           /* vextractf128 xmm0, ymm6, 1; vmovq rax, xmm0; ret */
    static const PieceCase k[] = {
        { "run-on into a chained piece", P_CMP, 9, P_SETE, 7, 0, 0x21, false, false, true, 1, 0 },
        { "jump to another function's piece", P_CMP "\xEB\x05", 11, P_SETE, 7, 5, 0x21, true, false, true, 1, 0 },
        { "jump into the middle of a row", P_CMP "\xEB\x06", 11, "\x90" P_SETE, 8, 5, 0x01, false, false, true, 1, 0 },
        { "upper half, chained piece", "\xC5\xF8\x28\xF1", 4, P_HI, 12, 0, 0x21, false, false, true, 0, PIECE_HI }, /* vmovaps xmm6, xmm1 */
        { "tail call", P_CMP "\xEB\x05", 11, P_SETE, 7, 5, 0x01, false, false, false, 0, 0 },
        { "tail call, handler flags", P_CMP "\xEB\x05", 11, P_SETE, 7, 5, 0x19, false, false, false, 0, 0 },
        { "tail call to a leaf function", P_CMP "\xEB\x05", 11, P_SETE, 7, 5, 0x01, false, true, false, 0, 0 },
    };
    for (size_t i = 0; i < sizeof k / sizeof *k; i++) {
        PieceRun now = piece_run(&k[i], false, 5), old = piece_run(&k[i], true, 5);
        CK(now.exits == k[i].piece && old.exits == k[i].piece, "%s: %llu and %llu exits counted", k[i].what, (unsigned long long)now.exits,
           (unsigned long long)old.exits);
        if (!k[i].piece) {
            CK(now.bytes == old.bytes, "%s: %llu bytes, %llu before: it must not get dearer", k[i].what, (unsigned long long)now.bytes, (unsigned long long)old.bytes);
            continue;
        }
        CK(now.rax == k[i].want, "%s: rax %llx, want %llx", k[i].what, (unsigned long long)now.rax, (unsigned long long)k[i].want);
        CK(old.rax == k[i].want_old, "%s: the old rule gives %llx, not %llx: the case proves nothing", k[i].what, (unsigned long long)old.rax,
           (unsigned long long)k[i].want_old);
        CK(now.bytes > old.bytes, "%s: %llu bytes, %llu before", k[i].what, (unsigned long long)now.bytes, (unsigned long long)old.bytes);
        CK(piece_run(&k[i], false, 6).rax == 0, "%s: rcx 5, rdx 6", k[i].what);
    }
#undef P_CMP
#undef P_SETE
#undef P_HI
}

static void run_benchmarks(void) {
    printf("=== CPU AOT HOT-PATH MICROBENCHMARKS ===\n");
    cpu_aot *a = cpu_aot_create(&(cpu_config){ .cache_size = 32u << 20, .tso = CPU_TSO_ELIDED, .tso_rcpc = true, .tso_split_vec = true }, NULL);
    uint8_t *code = ARENA + 0x100000;

    /* Bench 1: Indirect calls across 2048 16-byte-aligned targets (mirrors C++ virtual calls & COM vtables) */
    enum { NTARGETS = 2048 };
    uint64_t *tbl = (uint64_t *)(void *)(DATA + 0x100000);
    for (int i = 0; i < NTARGETS; i++) {
        uint8_t *fn = code + (size_t)i * 16;
        /* add rax, (i+1); ret */
        uint32_t v = (uint32_t)(i + 1);
        fn[0] = 0x48; fn[1] = 0x05; memcpy(fn + 2, &v, 4); fn[6] = 0xC3;
        tbl[i] = (uint64_t)fn;
    }
    /* Driver loop: xor eax, eax; push rbx; push rsi; push rdi; mov rbx, rcx; mov rsi, rdx; xor edi, edi;
     * loop: mov r10, rdi; and r10, 2047; call [rbx + r10*8]; inc rdi; dec rsi; jnz loop; pop rdi; pop rsi; pop rbx; ret */
    uint8_t *drv_ind = code + 0x10000;
    uint8_t *p = drv_ind;
    memcpy(p, "\x31\xC0"               /* xor eax, eax */
              "\x53\x56\x57"           /* push rbx; push rsi; push rdi */
              "\x48\x89\xCB"           /* mov rbx, rcx */
              "\x48\x89\xD6"           /* mov rsi, rdx */
              "\x31\xFF"               /* xor edi, edi */
              /* loop (+13): */
              "\x49\x89\xFA"           /* mov r10, rdi */
              "\x49\x81\xE2\xFF\x07\x00\x00" /* and r10, 2047 */
              "\x42\xFF\x14\xD3"       /* call [rbx + r10*8] */
              "\x48\xFF\xC7"           /* inc rdi */
              "\x48\xFF\xCE"           /* dec rsi */
              "\x75\xEA"               /* jnz loop (-22) */
              "\x5F\x5E\x5B\xC3", 39);

    /* Bench 2: Thunk call loop (calls registered cpu_aot_add_thunk2 N times inside guest loop) */
    uint64_t thunk_va = OS_MEM_HI + 0x4000;
    cpu_aot_add_thunk2(a, thunk_va, th_noop, (void *)(uintptr_t)7);
    uint8_t *drv_thk = code + 0x10100;
    memcpy(drv_thk, "\x53\x56\x57"           /* push rbx; push rsi; push rdi */
                    "\x48\x83\xEC\x20"       /* sub rsp, 32 */
                    "\x48\x89\xCB"           /* mov rbx, rcx (thunk_va) */
                    "\x48\x89\xD6"           /* mov rsi, rdx (count) */
                    "\x31\xFF"               /* xor edi, edi (acc) */
                    /* loop (+15): */
                    "\xBA\x03\x00\x00\x00"   /* mov edx, 3 */
                    "\x41\xB8\x05\x00\x00\x00" /* mov r8d, 5 */
                    "\xFF\xD3"               /* call rbx */
                    "\x48\x01\xC7"           /* add rdi, rax */
                    "\x48\xFF\xCE"           /* dec rsi */
                    "\x75\xEB"               /* jnz loop (-21) */
                    "\x48\x89\xF8"           /* mov rax, rdi */
                    "\x48\x83\xC4\x20"       /* add rsp, 32 */
                    "\x5F\x5E\x5B\xC3", 47);

    /* Bench 3: RDTSC loop */
    uint8_t *drv_tsc = code + 0x10200;
    memcpy(drv_tsc, "\x48\x89\xCE"       /* mov rsi, rcx */
                    "\x31\xDB"           /* xor ebx, ebx */
                    /* loop: */
                    "\x0F\x31"           /* rdtsc */
                    "\x48\x01\xC3"       /* add rbx, rax */
                    "\x48\xFF\xCE"       /* dec rsi */
                    "\x75\xF6"           /* jnz loop */
                    "\x48\x89\xD8\xC3", 19);

    /* Bench 4: Repeated RIP-relative vector loads + FMA3 self-alias loop */
    float *rvec = (float *)(void *)(DATA + 0x200000);
    for (int i = 0; i < 16; i++) rvec[i] = 1.0f + (float)i * 0.01f;
    uint8_t *drv_ripfma = code + 0x10300;
    p = drv_ripfma;
    /* vxorps xmm0, xmm0, xmm0 */
    memcpy(p, "\xC5\xF8\x57\xC0", 4); p += 4;
    uint8_t *loop_rf = p;
    /* 4x vmovaps xmm1..4, [rip+rvec+0..48]; 4x vfmadd231ps xmm0, xmm0, xmm1..4; dec rcx; jnz loop_rf; ret */
    for (int k = 0; k < 4; k++) {
        p[0] = 0xC5; p[1] = 0xF8; p[2] = 0x28; p[3] = (uint8_t)(0x05 | ((k + 1) << 3));
        int32_t d = (int32_t)((uint8_t *)(rvec + k * 4) - (p + 8));
        memcpy(p + 4, &d, 4); p += 8;
    }
    for (int k = 0; k < 4; k++) {
        /* vfmadd231ps xmm0, xmm0, xmm(k+1) */
        p[0] = 0xC4; p[1] = 0xE2; p[2] = 0x79; p[3] = 0xB8; p[4] = (uint8_t)(0xC0 | (k + 1)); p += 5;
    }
    memcpy(p, "\x48\xFF\xC9", 3); p += 3;
    int8_t rel = (int8_t)(loop_rf - (p + 2));
    p[0] = 0x75; p[1] = (uint8_t)rel; p += 2;
    *p++ = 0xC3;

    cpu_aot_add_code(a, (uint64_t)code, 0x20000, 0, NULL, 0);
    cpu_aot_add_rodata(a, (uint64_t)rvec, 64);

    cpu_ctx *c = cpu_ctx_create(a);
    uint64_t *g = cpu_ctx_gpr(c);
    cpu_error e;

    /* Run Bench 1 (1T indirect calls, 2048 targets, 524288 calls) */
    enum { IND_N = 524288 };
    uint64_t want_ind = (uint64_t)(IND_N / NTARGETS) * ((uint64_t)NTARGETS * (NTARGETS + 1) / 2);
    for (int i = 0; i < NTARGETS; i++) cpu_aot_compile(a, tbl[i], NULL);
    /* Warmup */
    g[CPU_RCX] = (uint64_t)tbl; g[CPU_RDX] = NTARGETS; g[CPU_RSP] = STK(0);
    CK(!cpu_call(c, (uint64_t)drv_ind, &e), "ind warmup: %s", e.msg);
    cpu_stats s0, s1; cpu_aot_stats(a, &s0);
    uint64_t t0 = now_ns();
    g[CPU_RCX] = (uint64_t)tbl; g[CPU_RDX] = IND_N; g[CPU_RSP] = STK(0);
    CK(!cpu_call(c, (uint64_t)drv_ind, &e) && g[CPU_RAX] == want_ind, "ind 1T");
    uint64_t dt = now_ns() - t0;
    cpu_aot_stats(a, &s1);
    printf("  indirect_call_512 (1T, %d calls): %.2f ns/call (dispatches=%llu)\n",
           IND_N, (double)dt / IND_N, (unsigned long long)(s1.dispatches - s0.dispatches));

    /* Run Bench 1b (4T indirect calls) */
    pthread_t th[4]; MtArg ma[4];
    cpu_aot_stats(a, &s0);
    t0 = now_ns();
    for (int i = 0; i < 4; i++) { ma[i] = (MtArg){ a, (uint64_t)drv_ind, (uint64_t)tbl, IND_N, i, want_ind }; pthread_create(&th[i], NULL, mt_indirect_worker, &ma[i]); }
    for (int i = 0; i < 4; i++) pthread_join(th[i], NULL);
    dt = now_ns() - t0;
    cpu_aot_stats(a, &s1);
    printf("  indirect_call_512 (4T, %d calls/T): %.2f ns/call wall-per-call (dispatches=%llu)\n",
           IND_N, (double)dt / (4.0 * IND_N), (unsigned long long)(s1.dispatches - s0.dispatches));

    /* Run Bench 2 (raw thunk calls inside guest loop) */
    enum { THK_N = 500000 };
    g[CPU_RCX] = thunk_va; g[CPU_RDX] = 1000; g[CPU_RSP] = STK(0);
    CK(!cpu_call(c, (uint64_t)drv_thk, &e), "thk warmup: %s", e.msg);
    t0 = now_ns();
    g[CPU_RCX] = thunk_va; g[CPU_RDX] = THK_N; g[CPU_RSP] = STK(0);
    CK(!cpu_call(c, (uint64_t)drv_thk, &e) && g[CPU_RAX] == (uint64_t)THK_N * 15ull, "thk run");
    dt = now_ns() - t0;
    printf("  raw_thunk2_call (%d calls): %.2f ns/call\n", THK_N, (double)dt / THK_N);

    /* Run Bench 3 (RDTSC) */
    enum { TSC_N = 500000 };
    g[CPU_RCX] = 100; g[CPU_RSP] = STK(0);
    CK(!cpu_call(c, (uint64_t)drv_tsc, &e), "tsc warmup: %s", e.msg);
    t0 = now_ns();
    g[CPU_RCX] = TSC_N; g[CPU_RSP] = STK(0);
    CK(!cpu_call(c, (uint64_t)drv_tsc, &e), "tsc run");
    dt = now_ns() - t0;
    printf("  rdtsc (%d ops): %.2f ns/op\n", TSC_N, (double)dt / TSC_N);

    /* Run Bench 4 (RIP-rel + FMA3 self-alias loop) */
    enum { RF_N = 1000000 };
    g[CPU_RCX] = 100; g[CPU_RSP] = STK(0);
    CK(!cpu_call(c, (uint64_t)drv_ripfma, &e), "ripfma warmup: %s", e.msg);
    t0 = now_ns();
    g[CPU_RCX] = RF_N; g[CPU_RSP] = STK(0);
    CK(!cpu_call(c, (uint64_t)drv_ripfma, &e), "ripfma run");
    dt = now_ns() - t0;
    printf("  riprel_4x_fma3_self (%d iters): %.2f ns/iter\n", RF_N, (double)dt / RF_N);

    /* Bench 6: 8192-target virtual dispatch across 512 KiB .text (tests jcache size + hash collisions) */
    enum { N8K = 8192, CALLS8K = 262144 };
    uint8_t *code8k = ARENA + 0x200000;
    uint64_t *tbl8k = (uint64_t *)(void *)(DATA + 0x600000);
    for (int i = 0; i < N8K; i++) {
        uint8_t *fn = code8k + (size_t)i * 64;
        uint32_t v = (uint32_t)(i + 1);
        fn[0] = 0x48; fn[1] = 0x05; memcpy(fn + 2, &v, 4); fn[6] = 0xC3;
        tbl8k[i] = (uint64_t)fn;
    }
    uint8_t *drv8k = code8k + 0x80000;
    memcpy(drv8k, "\x31\xC0"               /* xor eax, eax */
                  "\x53\x56\x57"           /* push rbx; push rsi; push rdi */
                  "\x48\x89\xCB"           /* mov rbx, rcx */
                  "\x48\x89\xD6"           /* mov rsi, rdx */
                  "\x31\xFF"               /* xor edi, edi */
                  "\x49\x89\xFA"           /* mov r10, rdi */
                  "\x49\x81\xE2\xFF\x1F\x00\x00" /* and r10, 8191 */
                  "\x42\xFF\x14\xD3"       /* call [rbx + r10*8] */
                  "\x48\xFF\xC7"           /* inc rdi */
                  "\x48\xFF\xCE"           /* dec rsi */
                  "\x75\xEA"               /* jnz loop (-22) */
                  "\x5F\x5E\x5B\xC3", 39);
    cpu_aot_add_code(a, (uint64_t)code8k, 0x90000, 0, NULL, 0);
    for (int i = 0; i < N8K; i++) cpu_aot_compile(a, tbl8k[i], NULL);
    uint64_t want8k = (uint64_t)(CALLS8K / N8K) * ((uint64_t)N8K * (N8K + 1) / 2);
    g[CPU_RCX] = (uint64_t)tbl8k; g[CPU_RDX] = N8K; g[CPU_RSP] = STK(0);
    CK(!cpu_call(c, (uint64_t)drv8k, &e), "8k warmup: %s", e.msg);
    cpu_aot_stats(a, &s0);
    t0 = now_ns();
    g[CPU_RCX] = (uint64_t)tbl8k; g[CPU_RDX] = CALLS8K; g[CPU_RSP] = STK(0);
    CK(!cpu_call(c, (uint64_t)drv8k, &e) && g[CPU_RAX] == want8k, "8k 1T");
    dt = now_ns() - t0;
    cpu_aot_stats(a, &s1);
    printf("  indirect_call_8192 (1T, %d calls): %.2f ns/call (dispatches=%llu)\n",
           CALLS8K, (double)dt / CALLS8K, (unsigned long long)(s1.dispatches - s0.dispatches));
    cpu_aot_stats(a, &s0);
    t0 = now_ns();
    for (int i = 0; i < 4; i++) { ma[i] = (MtArg){ a, (uint64_t)drv8k, (uint64_t)tbl8k, CALLS8K, i, want8k }; pthread_create(&th[i], NULL, mt_indirect_worker, &ma[i]); }
    for (int i = 0; i < 4; i++) pthread_join(th[i], NULL);
    dt = now_ns() - t0;
    cpu_aot_stats(a, &s1);
    printf("  indirect_call_8192 (4T, %d calls/T): %.2f ns/call wall-per-call (dispatches=%llu)\n",
           CALLS8K, (double)dt / (4.0 * CALLS8K), (unsigned long long)(s1.dispatches - s0.dispatches));

    cpu_ctx_destroy(c);
    cpu_aot_destroy(a);
}

static uint64_t g_thk_seen_flags;
static cpu_ymm g_thk_seen_ymm[6];
static void th_check_ymm_flags(cpu_ctx *c, void *u) {
    (void)u;
    g_thk_seen_flags = cpu_ctx_flags(c);
    for (int i = 0; i < 6; i++) cpu_ctx_get_ymm(c, i, &g_thk_seen_ymm[i]);
    /* Modify YMM0 upper 128 and toggle CF/ZF in flags to verify reload back to guest */
    cpu_ymm y = g_thk_seen_ymm[0];
    y.u64[2] ^= 0x5555555555555555ull;
    y.u64[3] ^= 0xAAAAAAAAAAAAAAAAull;
    cpu_ctx_set_ymm(c, 0, &y);
    cpu_ctx_set_flags(c, (g_thk_seen_flags & ~CPU_CF) | CPU_ZF);
}

static void test_review_fixes(void) {
    cpu_aot *a = cpu_aot_create(&(cpu_config){ .tso = CPU_TSO_ELIDED, .tso_rcpc = true, .tso_split_vec = true }, NULL);
    CK(a != NULL, "review create");
    uint8_t *code = ARENA + 0x8000;
    uint8_t *p = code;

    /* 3a. s_thunk preserves YMM0..5 high halves and EFLAGS (CF/ZF/SF/OF/PF) in both directions */
    uint64_t thk_va = OS_MEM_HI + 0x9000;
    CK(cpu_aot_add_thunk2(a, thk_va, th_check_ymm_flags, NULL) == CPU_OK, "add thunk");
    uint8_t *fn_thk_yf = p;
    /* sub rsp, 40; sub rcx, rdx (0-1=-1: CF=1, SF=1, PF=1, ZF=0, OF=0);
     * jns +0; jnc +0; jnp +0 (keeps SF/CF/PF live so SUBS+PF are materialized before call r8);
     * call r8 (thk_va); setc al; setz dl; movzx eax, al; movzx edx, dl; shl edx, 8; or eax, edx; add rsp, 40; ret */
    static const uint8_t code_thk_yf[] =
        "\x48\x83\xEC\x28"       /* sub rsp, 40 */
        "\x48\x29\xD1"           /* sub rcx, rdx */
        "\x79\x00"               /* jns +0 */
        "\x73\x00"               /* jnc +0 */
        "\x7B\x00"               /* jnp +0 */
        "\x41\xFF\xD0"           /* call r8 */
        "\x0F\x92\xC0"           /* setc al */
        "\x0F\x94\xC2"           /* setz dl */
        "\x0F\xB6\xC0"           /* movzx eax, al */
        "\x0F\xB6\xD2"           /* movzx edx, dl */
        "\xC1\xE2\x08"           /* shl edx, 8 */
        "\x09\xD0"               /* or eax, edx */
        "\x48\x83\xC4\x28"       /* add rsp, 40 */
        "\xC3";
    memcpy(p, code_thk_yf, sizeof(code_thk_yf) - 1); p += sizeof(code_thk_yf) - 1;

    /* 3b. INT3 right after ADD (FK_ADD inverted carry!) must report canonical CF in cpu_ctx_flags */
    uint8_t *fn_add_int3 = p;
    /* add rcx, rdx; int3 */
    static const uint8_t code_add_int3[] = "\x48\x01\xD1\xCC";
    memcpy(p, code_add_int3, sizeof(code_add_int3) - 1); p += sizeof(code_add_int3) - 1;

    /* 3c. Large stack mask (AND rsp, -8192) must not break execution */
    uint8_t *fn_big_mask = p;
    static const uint8_t code_big_mask[] =
        "\x55"                           /* push rbp */
        "\x48\x89\xE5"                   /* mov rbp, rsp */
        "\x48\x81\xE4\x00\xE0\xFF\xFF"   /* and rsp, -8192 */
        "\x48\x83\xEC\x20"               /* sub rsp, 32 */
        "\x48\x89\x0C\x24"               /* mov [rsp], rcx */
        "\x48\x8B\x04\x24"               /* mov rax, [rsp] */
        "\x48\x89\xEC"                   /* mov rsp, rbp */
        "\x5D\xC3";
    memcpy(p, code_big_mask, sizeof(code_big_mask) - 1); p += sizeof(code_big_mask) - 1;

    cpu_aot_add_code(a, (uint64_t)code, (size_t)(p - code), 0, NULL, 0);
    cpu_ctx *c = cpu_ctx_create(a);
    uint64_t *g = cpu_ctx_gpr(c);
    cpu_error e;

    /* Check 3a */
    cpu_ymm init_y[6];
    for (int i = 0; i < 6; i++) {
        init_y[i].u64[0] = 0x1000000000000000ull + (uint64_t)i;
        init_y[i].u64[1] = 0x2000000000000000ull + (uint64_t)i;
        init_y[i].u64[2] = 0x3000000000000000ull + (uint64_t)i * 0x1111ull;
        init_y[i].u64[3] = 0x4000000000000000ull + (uint64_t)i * 0x2222ull;
        cpu_ctx_set_ymm(c, i, &init_y[i]);
    }
    g_thk_seen_flags = 0;
    memset(g_thk_seen_ymm, 0, sizeof g_thk_seen_ymm);
    g[CPU_RCX] = 0; g[CPU_RDX] = 1; /* 0 - 1 = -1 -> CF=1, SF=1, PF=1 (0xFF has 8 bits), ZF=0, OF=0 */
    g[CPU_R8] = thk_va; g[CPU_RSP] = STK(0);
    CK(cpu_call(c, (uint64_t)fn_thk_yf, &e) == CPU_OK, "thunk ymm/flags: %s", e.msg);
    CK((g_thk_seen_flags & (CPU_CF | CPU_SF | CPU_PF | CPU_ZF | CPU_OF)) == (CPU_CF | CPU_SF | CPU_PF),
       "thunk saw exact flags: 0x%llx", (unsigned long long)g_thk_seen_flags);
    for (int i = 0; i < 6; i++)
        CK(memcmp(&g_thk_seen_ymm[i], &init_y[i], 32) == 0, "thunk saw YMM%d full 256-bit", i);
    cpu_ymm after_y0; cpu_ctx_get_ymm(c, 0, &after_y0);
    CK(after_y0.u64[2] == (init_y[0].u64[2] ^ 0x5555555555555555ull) &&
       after_y0.u64[3] == (init_y[0].u64[3] ^ 0xAAAAAAAAAAAAAAAAull), "guest saw updated YMM0 hi");
    CK((g[CPU_RAX] & 0xFFFFu) == 0x0100u, "guest saw thunk-modified flags (CF=0, ZF=1): got 0x%llx", (unsigned long long)g[CPU_RAX]);

    /* Check 3b: INT3 after ADD with CF=1 and CF=0 */
    g[CPU_RCX] = ~0ull; g[CPU_RDX] = 1; g[CPU_RSP] = STK(0);
    CK(cpu_call(c, (uint64_t)fn_add_int3, &e) == CPU_ERR_TRAP, "add+int3 CF=1 trap");
    CK((cpu_ctx_flags(c) & CPU_CF) != 0 && (cpu_ctx_flags(c) & CPU_ZF) != 0,
       "add+int3 CF=1 canonical flags: 0x%llx", (unsigned long long)cpu_ctx_flags(c));
    g[CPU_RCX] = 1; g[CPU_RDX] = 2; g[CPU_RSP] = STK(0);
    CK(cpu_call(c, (uint64_t)fn_add_int3, &e) == CPU_ERR_TRAP, "add+int3 CF=0 trap");
    CK((cpu_ctx_flags(c) & CPU_CF) == 0 && (cpu_ctx_flags(c) & CPU_ZF) == 0,
       "add+int3 CF=0 canonical flags: 0x%llx", (unsigned long long)cpu_ctx_flags(c));

    /* Check 3c: AND rsp, -8192 */
    g[CPU_RCX] = 0x123456789ABCDEF0ull; g[CPU_RSP] = STK(0);
    CK(cpu_call(c, (uint64_t)fn_big_mask, &e) == CPU_OK && g[CPU_RAX] == 0x123456789ABCDEF0ull, "big mask stack");

    /* Check 3d: per-context dispatches folded on stats & destroy */
    cpu_stats st_alive, st_after;
    cpu_aot_stats(a, &st_alive);
    CK(st_alive.dispatches >= 1, "per-ctx dispatches visible while alive: %llu", (unsigned long long)st_alive.dispatches);
    cpu_ctx_destroy(c);
    cpu_aot_stats(a, &st_after);
    CK(st_after.dispatches == st_alive.dispatches, "per-ctx dispatches preserved after ctx destroy: %llu vs %llu",
       (unsigned long long)st_after.dispatches, (unsigned long long)st_alive.dispatches);
    cpu_aot_destroy(a);
}

typedef struct { uint64_t value; unsigned faults, fast, attempts; bool refuse; } StoreCheck;
static bool try_store(void *ctx, uint64_t addr, uint64_t value) {
    StoreCheck *t = ctx;
    t->attempts++;
    if (t->refuse || addr != (uint64_t)DATA) return false;
    t->fast++;
    t->value = value;
    return true;
}
static cpu_fault_action on_store(void *ctx, cpu_fault *f) {
    StoreCheck *t = ctx;
    if (f->addr != (uint64_t)DATA || f->bytes != 8 || f->guest_rip != (uint64_t)ARENA + 0x8003)
        return CPU_FAULT_TITLE;
    t->faults++;
    f->hand = &t->value;
    return CPU_FAULT_BY_HAND;
}

static void test_hot_store(void) {
    StoreCheck t = {0};
    cpu_aot *a = cpu_aot_create(&(cpu_config){ .tso = CPU_TSO_ELIDED, .tso_rcpc = true,
                                .try_store64 = try_store, .store_ctx = &t }, NULL);
    cpu_aot_set_fault_cb(a, on_store, &t);
    uint8_t *code = ARENA + 0x8000;
    /* cmp rdx,rcx; mov [rcx-8],rdx; setb al; ret */
    const uint8_t fn[] = {0x48,0x39,0xca, 0x48,0x89,0x51,0xf8, 0x0f,0x92,0xc0, 0xc3};
    memcpy(code, fn, sizeof fn);
    cpu_aot_add_code(a, (uint64_t)code, sizeof fn, 0, NULL, 0);
    cpu_ctx *c = cpu_ctx_create(a);
    uint64_t *g = cpu_ctx_gpr(c);
    cpu_error e;
    CK(!mprotect(DATA, 16384, PROT_NONE), "protect");
    for (unsigned i = 0; i < 152; ++i) {
        uint64_t value = (i & 1) ? UINT64_MAX - i : i;
        t.refuse = i >= 144;
        g[CPU_RSP] = STK(0);
        g[CPU_RCX] = (uint64_t)DATA + 8;
        g[CPU_RDX] = value;
        cpu_ymm y = {.u64 = {i, value, i+1, ~value}}, z;
        cpu_ctx_set_ymm(c, 0, &y);
        CK(cpu_call(c, (uint64_t)code, &e) == CPU_OK, "store: %s", e.msg);
        cpu_ctx_get_ymm(c, 0, &z);
        CK(t.value == value && g[CPU_RDX] == value && (g[CPU_RAX] & 255) == !(i & 1) &&
           !memcmp(&y, &z, sizeof y), "store value or state %u", i);
    }
    CK(t.faults == 136 && t.fast == 16, "faults=%u fast=%u", t.faults, t.fast);
    CK(!mprotect(DATA, 16384, PROT_READ | PROT_WRITE), "unprotect");
    g[CPU_RSP] = STK(0);
    g[CPU_RDX] = 123;
    CK(cpu_call(c, (uint64_t)code, &e) == CPU_OK && *(uint64_t *)DATA == 123, "retry on writable memory");
    unsigned before = t.attempts;
    g[CPU_RSP] = STK(0);
    g[CPU_RCX] = (uint64_t)DATA + 16384 + 8;
    g[CPU_RDX] = 456;
    CK(cpu_call(c, (uint64_t)code, &e) == CPU_OK && *(uint64_t *)(DATA + 16384) == 456 &&
       before == t.attempts, "different page must bypass callback");
    cpu_ctx_destroy(c);
    cpu_aot_destroy(a);
}

typedef struct {
    uint64_t words[8], pc;
    _Atomic unsigned calls, done, faults;
    bool refuse, accept_byte;
    _Atomic unsigned bytes;
} ScalarCheck;

static uint64_t scalar_offset(uint64_t addr) {
    if (addr >= (uint64_t)DATA + 32768) return addr - (uint64_t)DATA - 32768;
    return addr - (uint64_t)DATA;
}

static bool try_byte(void *ctx, uint64_t addr, uint8_t value) {
    ScalarCheck *t = ctx;
    if (!t->accept_byte || scalar_offset(addr) != 8) return false;
    ((uint8_t *)t->words)[8] = value;
    t->bytes++;
    return true;
}

static bool try_scalar(void *ctx, uint64_t addr, unsigned bytes, bool write,
                       void (*perform)(void *, void *), void *arg) {
    ScalarCheck *t = ctx;
    t->calls++;
    (void)write;
    if (t->refuse || scalar_offset(addr) > sizeof t->words - bytes) return false;
    t->done++;
    perform(arg, (uint8_t *)t->words + scalar_offset(addr));
    return true;
}

static cpu_fault_action on_scalar(void *ctx, cpu_fault *f) {
    ScalarCheck *t = ctx;
    if (f->guest_rip != t->pc || scalar_offset(f->addr) > sizeof t->words - f->bytes) return CPU_FAULT_TITLE;
    t->faults++;
    f->hand = (uint8_t *)t->words + scalar_offset(f->addr);
    return CPU_FAULT_BY_HAND;
}

typedef struct {
    cpu_ctx *c;
    uint64_t pc, sp, sum;
} ScalarWorker;

static void *scalar_adds(void *arg) {
    ScalarWorker *w = arg;
    uint64_t *g = cpu_ctx_gpr(w->c);
    for (unsigned i = 0; i < 4096; ++i) {
        g[CPU_RCX] = (uint64_t)DATA + 8;
        g[CPU_RDX] = 1;
        g[CPU_RSP] = w->sp;
        cpu_error e;
        if (cpu_call(w->c, w->pc, &e) != CPU_OK) return arg;
        w->sum += g[CPU_RDX];
    }
    return NULL;
}

static void test_hot_scalar(void) {
    /* The same code runs on a normal page and a checked alias. Compare
     * success, refused fast paths, and bypass on another page. */
    static const uint8_t programs[][16] = {
        {0xf0,0x0f,0xb1,0x11,0x41,0x0f,0x94,0xc0,0xc3},      /* lock cmpxchg [rcx],edx; sete r8b */
        {0xf0,0x48,0x0f,0xc1,0x11,0x41,0x0f,0x92,0xc0,0xc3}, /* lock xadd [rcx],rdx; setb r8b */
        {0x48,0x87,0x11,0xc3},                               /* xchg [rcx],rdx */
        {0x48,0x8b,0x59,0xf8,0xc3},                          /* mov rbx,[rcx-8] */
        {0x0f,0xb7,0x41,0x02,0xc3},                          /* movzx eax,word [rcx+2] */
        {0x89,0x51,0x04,0xc3},                               /* mov [rcx+4],edx */
        {0x88,0x11,0xc3},                                    /* mov [rcx],dl */
        {0xc5,0xf8,0x10,0x29,0xc3},                          /* vmovups xmm5,[rcx] */
    };
    ScalarCheck t = {0};
    cpu_aot *a = cpu_aot_create(&(cpu_config){ .tso = CPU_TSO_ELIDED, .tso_rcpc = true,
        .tso_split_vec = true, .no_abi = true, .try_scalar = try_scalar, .try_store8 = try_byte, .store_ctx = &t }, NULL);
    cpu_aot_set_fault_cb(a, on_scalar, &t);
    uint8_t *code = ARENA + 0x9000;
    memcpy(code, programs, sizeof programs);
    cpu_aot_add_code(a, (uint64_t)code, sizeof programs, 0, NULL, 0);
    cpu_ctx *c = cpu_ctx_create(a);
    uint64_t *g = cpu_ctx_gpr(c);
    CK(!mprotect(DATA, 16384, PROT_NONE), "scalar protect");
    CK(!mprotect(DATA + 32768, 16384, PROT_NONE), "second page protect");
    for (unsigned k = 0; k < sizeof programs / sizeof programs[0]; k++) {
        t.pc = (uint64_t)code + k * sizeof programs[0];
        t.calls = t.done = t.faults = 0;
        for (unsigned i = 0; i < 96; i++) {
            uint64_t want[16] = {0};
            cpu_ymm expected = {0};
            uint8_t *direct = DATA + 16384;
            for (unsigned j = 0; j < 8; j++) t.words[j] = (uint64_t)(i + j) * 0x8108098abdec2147ull;
            memcpy(direct, t.words, sizeof t.words);
            uint8_t *checked = DATA + (i & 1) * 32768;
            t.refuse = i >= 64 && i < 72;
            t.accept_byte = k == 6 && (i == 0 || i == 95);
            for (unsigned pass = 0; pass < 2; pass++) {
                for (unsigned j = 0; j < 16; j++) g[j] = UINT64_MAX - i - j;
                g[CPU_RAX] = t.words[1] ^ (i & 1);
                g[CPU_RCX] = (uint64_t)(pass ? checked : direct) + 8;
                g[CPU_RSP] = STK(0);
                cpu_ymm y = {.u64 = {i, ~i, i + 1, UINT64_MAX}};
                cpu_ctx_set_ymm(c, 5, &y);
                cpu_error e;
                unsigned before = t.calls;
                CK(cpu_call(c, t.pc, &e) == CPU_OK, "scalar %u call %u: %s", k, i, e.msg);
                cpu_ctx_get_ymm(c, 5, &y);
                if (!pass) {
                    CK(t.calls == before, "scalar %u different page", k);
                    memcpy(want, g, sizeof want);
                    want[CPU_RCX] = (uint64_t)checked + 8;
                    expected = y;
                } else {
                    CK(!memcmp(want, g, sizeof want) && !memcmp(&expected, &y, sizeof y) &&
                       !memcmp(direct, t.words, sizeof t.words), "scalar %u state after %u", k, i);
                }
            }
        }
        CK(t.done >= 56 && t.calls == t.done + 2 && t.faults, "scalar %u fast=%u calls=%u faults=%u",
           k, t.done, t.calls, t.faults);
    }
    CK(t.bytes == 2, "cold and promoted byte store callbacks (%u)", t.bytes);
    /* Contend on the same promoted LOCK XADD and check both the final
     * count and the old values seen by the four translated callers. */
    t.pc = (uint64_t)code + sizeof programs[0];
    t.refuse = false;
    t.words[1] = 0;
    t.faults = 0;
    ScalarWorker workers[4];
    pthread_t threads[4];
    for (unsigned i = 0; i < 4; ++i) {
        workers[i] = (ScalarWorker){ cpu_ctx_create(a), t.pc, STK(i + 1), 0 };
        if (pthread_create(&threads[i], NULL, scalar_adds, &workers[i])) abort();
    }
    uint64_t sum = 0;
    for (unsigned i = 0; i < 4; ++i) {
        void *ret;
        CK(!pthread_join(threads[i], &ret) && !ret, "concurrent XADD %u", i);
        sum += workers[i].sum;
        cpu_ctx_destroy(workers[i].c);
    }
    CK(!t.faults && t.words[1] == 16384 && sum == 16384ull * 16383 / 2, "concurrent XADD state");
    CK(!mprotect(DATA, 16384, PROT_READ | PROT_WRITE), "scalar unprotect");
    CK(!mprotect(DATA + 32768, 16384, PROT_READ | PROT_WRITE), "second page unprotect");
    cpu_ctx_destroy(c);
    cpu_aot_destroy(a);
}


// The game's burst of stores by hand (game rva 0x50b9c12 / 0x50b9789): AVX stores into 0x31c-byte structs on a 16 KiB page that stays protected for a
// neighbour the GPU owns. For x86's memory order the 16- and 32-byte stores are split into 8-byte STLURs; with that stride most pieces are unaligned,
// and those across 16 bytes are patched after an alignment fault. Each site must be promoted after 16 faults, or every store stays a Mach fault for
// ever. old_contract (--neg): the embedder refuses unaligned accesses; the bound on the faults must then fail.
typedef struct {
    uint8_t shadow[16384];
    _Atomic unsigned faults, calls, done;
    bool old_contract;
} BurstCheck;

static bool burst_try(void *ctx, uint64_t addr, unsigned bytes, bool write,
                      void (*perform)(void *, void *), void *arg) {
    BurstCheck *t = ctx;
    (void)write;
    t->calls++;
    uint64_t off = addr - (uint64_t)DATA;
    if (off >= 16384 || off + bytes > 16384) return false;
    if (t->old_contract ? (addr & (bytes - 1)) != 0 : off / 4096 != (off + bytes - 1) / 4096) return false;   /* mem rules */
    t->done++;
    perform(arg, t->shadow + off);
    return true;
}

static cpu_fault_action on_burst(void *ctx, cpu_fault *f) {
    BurstCheck *t = ctx;
    uint64_t off = f->addr - (uint64_t)DATA;
    if (off >= 16384 || off + f->bytes > 16384) return CPU_FAULT_TITLE;
    t->faults++;
    f->hand = t->shadow + off;
    return CPU_FAULT_BY_HAND;
}

/* Returns 1 when the fault bound held */
static int test_byhand_burst(bool old_contract) {
    static const uint8_t fn[] = {
        0xc5,0xf8,0x11,0x02,                    /* vmovups [rdx],xmm0 */
        0xc5,0xf8,0x13,0x42,0x10,               /* vmovlps [rdx+0x10],xmm0 */
        0xc4,0xe3,0x79,0x17,0x42,0x18,0x02,     /* vextractps [rdx+0x18],xmm0,2 */
        0xc5,0xfa,0x11,0x4a,0x1c,               /* vmovss [rdx+0x1c],xmm1 */
        0xc5,0xfc,0x11,0x42,0x20,               /* vmovups [rdx+0x20],ymm0 */
        0xc3,
    };
    enum { SITES = 9, ENTRIES = 4, FRAMES = 64, STRIDE = 0x31c, BASE = 0x40 };
    static BurstCheck t;
    memset(&t, 0, sizeof t);
    t.old_contract = old_contract;
    cpu_aot *a = cpu_aot_create(&(cpu_config){ .tso = CPU_TSO_ELIDED, .tso_rcpc = true,
        .tso_split_vec = true, .no_abi = true, .try_scalar = burst_try, .store_ctx = &t }, NULL);
    cpu_aot_set_fault_cb(a, on_burst, &t);
    uint8_t *code = ARENA + 0xA000, *direct = DATA + 16384;
    memcpy(code, fn, sizeof fn);
    cpu_aot_add_code(a, (uint64_t)code, sizeof fn, 0, NULL, 0);
    cpu_ctx *c = cpu_ctx_create(a);
    uint64_t *g = cpu_ctx_gpr(c);
    memset(direct, 0, 16384);
    CK(!mprotect(DATA, 16384, PROT_NONE), "burst protect");
    bool ok = true;
    for (unsigned fr = 0; fr < FRAMES; fr++) {
        for (unsigned k = 0; k < ENTRIES; k++) {
            for (unsigned pass = 0; pass < 2; pass++) {   /* the same values: writable page, then by-hand page */
                cpu_ymm y0 = {.u64 = {fr * 0x9e3779b97f4a7c15ull + k, ~(uint64_t)fr, fr ^ 0x5555ull, k * 0x0123456789abcdefull}};
                cpu_ymm y1 = {.u64 = {0xa5a5a5a500000000ull | (fr << 8) | k, 0, 0, 0}};
                cpu_ctx_set_ymm(c, 0, &y0);
                cpu_ctx_set_ymm(c, 1, &y1);
                g[CPU_RSP] = STK(0);
                g[CPU_RDX] = (uint64_t)(pass ? DATA : direct) + BASE + k * STRIDE;
                cpu_error e;
                if (cpu_call(c, (uint64_t)code, &e) != CPU_OK) { ok = false; CK(0, "burst call %u/%u: %s", fr, k, e.msg); }
            }
        }
    }
    CK(ok && !memcmp(t.shadow, direct, 16384), "burst: by-hand / promoted bytes match the writable run");
    cpu_stats st;
    cpu_aot_stats(a, &st);
    const unsigned stores = FRAMES * ENTRIES * SITES, bound = SITES * 16 + 64;
    printf("BYHAND_BURST%s stores=%u faults=%u helper_calls=%u helper_done=%u align_patches=%llu bp_promoted=%llu\n",
           old_contract ? "(neg)" : "", stores, t.faults, t.calls, t.done,
           (unsigned long long)st.align_patches, (unsigned long long)st.bp_promoted);
    int held = t.faults <= bound && st.bp_promoted >= 1;
    if (!old_contract) {
        CK(st.align_patches >= 1, "burst: the 0x31c stride must backpatch a 16-byte-crossing piece");
        CK(held, "burst: faults=%u > %u or bp_promoted=%llu", t.faults, bound, (unsigned long long)st.bp_promoted);
    }
    CK(!mprotect(DATA, 16384, PROT_READ | PROT_WRITE), "burst unprotect");
    cpu_ctx_destroy(c);
    cpu_aot_destroy(a);
    return held;
}

// Another loop of the game (rva 0x50b977d..0x50b983c): vxorps; mov qword [rdx+0x40],0; 24 x vmovups [rdx+disp],ymm0. Each 32-byte store is four
// 8-byte STLUR pieces, half of them patched for alignment: about 100 sites to promote in one block of more than 256 host words, with those of the
// called helpers (rva 0x50b99eb / 0x50b9c0b) in between. A promotion table with one way, indexed by (host word & 255), lets two sites 256 words apart
// reset each other's count, so neither reaches 16. After a warm-up only stores crossing a 4 KiB boundary may fault.
static const uint8_t g_burst24[] = {
    0xc5,0xf8,0x57,0xc0,0x48,0xc7,0x42,0x40,0x00,0x00,0x00,0x00,0xc5,0xfc,0x11,0x42,0x20,0xc5,0xfc,0x11,0x02,0xc5,0xfc,
    0x11,0x42,0x5c,0xc5,0xfc,0x11,0x42,0x6c,0xc5,0xfc,0x11,0x82,0x9c,0x00,0x00,0x00,0xc5,0xfc,0x11,0x82,0xac,0x00,0x00,
    0x00,0xc5,0xfc,0x11,0x82,0xdc,0x00,0x00,0x00,0xc5,0xfc,0x11,0x82,0xec,0x00,0x00,0x00,0xc5,0xfc,0x11,0x82,0x1c,0x01,
    0x00,0x00,0xc5,0xfc,0x11,0x82,0x2c,0x01,0x00,0x00,0xc5,0xfc,0x11,0x82,0x5c,0x01,0x00,0x00,0xc5,0xfc,0x11,0x82,0x6c,
    0x01,0x00,0x00,0xc5,0xfc,0x11,0x82,0xac,0x01,0x00,0x00,0xc5,0xfc,0x11,0x82,0x9c,0x01,0x00,0x00,0xc5,0xfc,0x11,0x82,
    0xec,0x01,0x00,0x00,0xc5,0xfc,0x11,0x82,0xdc,0x01,0x00,0x00,0xc5,0xfc,0x11,0x82,0x2c,0x02,0x00,0x00,0xc5,0xfc,0x11,
    0x82,0x1c,0x02,0x00,0x00,0xc5,0xfc,0x11,0x82,0x6c,0x02,0x00,0x00,0xc5,0xfc,0x11,0x82,0x5c,0x02,0x00,0x00,0xc5,0xfc,
    0x11,0x82,0xac,0x02,0x00,0x00,0xc5,0xfc,0x11,0x82,0x9c,0x02,0x00,0x00,0xc5,0xfc,0x11,0x82,0xec,0x02,0x00,0x00,0xc5,
    0xfc,0x11,0x82,0xdc,0x02,0x00,0x00,
    0xc3,
};
/* rva 0x50b99eb..0x50b9a0f (vshufpd; vmovupd [rdx],ymm2; vextractps [rdx+0x20]; vmovaps xmm1,[rcx+0x470]; vmovlps [rdx+0x24];
 * vextractps [rdx+0x2c]) and rva 0x50b9c0b..0x50b9c4c (vinsertps; vmovups [rdx],xmm0; ... vmovss [rdx+0x2c]). */
static const uint8_t g_burst_b[] = {
    0xc5,0xed,0xc6,0xd3,0x02,0xc5,0xfd,0x11,0x12,0xc4,0xe3,0x79,0x17,0x4a,0x20,0x02,0xc5,0xf8,0x28,0x89,0x70,0x04,0x00,
    0x00,0xc5,0xf8,0x13,0x4a,0x24,0xc4,0xe3,0x79,0x17,0x4a,0x2c,0x02,
    0xc3,
};
static const uint8_t g_burst_c[] = {
    0xc4,0xe3,0x79,0x21,0x41,0x30,0x30,0xc5,0xf8,0x11,0x02,0xc5,0xf8,0x28,0x41,0x10,0xc5,0xfa,0x10,0x49,0x34,0xc5,0xf8,
    0x13,0x42,0x10,0xc4,0xe3,0x79,0x17,0x42,0x18,0x02,0xc5,0xfa,0x11,0x4a,0x1c,0xc5,0xf8,0x28,0x41,0x20,0xc5,0xfa,0x10,
    0x49,0x38,0xc5,0xf8,0x13,0x42,0x20,0xc4,0xe3,0x79,0x17,0x42,0x28,0x02,0xc5,0xfa,0x11,0x4a,0x2c,
    0xc3,
};

/* Host accesses (offset from rdx, bytes) of the three blocks: 8-byte pieces of the split 16/32-byte stores. */
typedef struct { uint16_t off; uint8_t bytes; } Piece;
static unsigned burst_pieces(unsigned f, Piece *p) {
    static const uint16_t ymm[] = {0x20,0x00,0x5c,0x6c,0x9c,0xac,0xdc,0xec,0x11c,0x12c,0x15c,0x16c,0x1ac,0x19c,0x1ec,0x1dc,
                                   0x22c,0x21c,0x26c,0x25c,0x2ac,0x29c,0x2ec,0x2dc};
    unsigned n = 0;
    if (f == 0) {
        p[n++] = (Piece){0x40, 8};
        for (unsigned i = 0; i < sizeof ymm / sizeof ymm[0]; i++) for (unsigned j = 0; j < 4; j++) p[n++] = (Piece){(uint16_t)(ymm[i] + 8 * j), 8};
    } else if (f == 1) {
        for (unsigned j = 0; j < 4; j++) p[n++] = (Piece){(uint16_t)(8 * j), 8};
        p[n++] = (Piece){0x20, 4}; p[n++] = (Piece){0x24, 8}; p[n++] = (Piece){0x2c, 4};
    } else {
        p[n++] = (Piece){0x00, 8}; p[n++] = (Piece){0x08, 8}; p[n++] = (Piece){0x10, 8}; p[n++] = (Piece){0x18, 4};
        p[n++] = (Piece){0x1c, 4}; p[n++] = (Piece){0x20, 8}; p[n++] = (Piece){0x28, 4}; p[n++] = (Piece){0x2c, 4};
    }
    return n;
}

// Returns 1 when no store faults any more: in the last frames only pieces across a 4 KiB unit, which always go through the fault, may do so, once
// each.
static void test_byhand_burst24(void) {
    enum { ENTRIES = 19, FRAMES = 48, TAIL = 8, STRIDE = 0x31c, BASE = 0x40 };
    static BurstCheck t;
    memset(&t, 0, sizeof t);
    cpu_aot *a = cpu_aot_create(&(cpu_config){ .tso = CPU_TSO_ELIDED, .tso_rcpc = true,
        .tso_split_vec = true, .no_abi = true, .try_scalar = burst_try, .store_ctx = &t }, NULL);
    cpu_aot_set_fault_cb(a, on_burst, &t);
    uint8_t *code = ARENA + 0xB000, *direct = DATA + 16384;
    uint8_t *fb = code + 0x400, *fc = code + 0x800, *src = ARENA + 0xC000;
    memcpy(code, g_burst24, sizeof g_burst24);
    memcpy(fb, g_burst_b, sizeof g_burst_b);
    memcpy(fc, g_burst_c, sizeof g_burst_c);
    for (unsigned i = 0; i < 0x480; i++) src[i] = (uint8_t)(i * 37 + 11);
    cpu_aot_add_code(a, (uint64_t)code, 0x900, 0, NULL, 0);
    cpu_ctx *c = cpu_ctx_create(a);
    uint64_t *g = cpu_ctx_gpr(c);
    memset(direct, 0, 16384);
    CK(!mprotect(DATA, 16384, PROT_NONE), "burst24 protect");
    bool ok = true;
    unsigned tail_faults = 0;
    for (unsigned fr = 0; fr < FRAMES; fr++) {
        unsigned before = t.faults;
        for (unsigned k = 0; k < ENTRIES; k++) {
            const uint8_t *fns[] = { code, fb, fc };
            for (unsigned f = 0; f < 3; f++) {
                for (unsigned pass = 0; pass < 2; pass++) {
                    cpu_ymm y0 = {.u64 = {fr * 0x9e3779b97f4a7c15ull + k, ~(uint64_t)fr, fr ^ 0x5555ull, k * 0x0123456789abcdefull}};
                    cpu_ymm y2 = {.u64 = {k, fr, ~(uint64_t)k, 0x77}}, y3 = {.u64 = {fr * 3ull, k * 5ull, 1, 2}};
                    cpu_ctx_set_ymm(c, 0, &y0);
                    cpu_ctx_set_ymm(c, 2, &y2);
                    cpu_ctx_set_ymm(c, 3, &y3);
                    g[CPU_RSP] = STK(0);
                    g[CPU_RCX] = (uint64_t)src;
                    g[CPU_RDX] = (uint64_t)(pass ? DATA : direct) + BASE + k * STRIDE + (f ? 0x5c : 0);
                    cpu_error e;
                    if (cpu_call(c, (uint64_t)fns[f], &e) != CPU_OK) { ok = false; CK(0, "burst24 call %u/%u/%u: %s", fr, k, f, e.msg); }
                }
            }
        }
        if (fr >= FRAMES - TAIL) tail_faults += t.faults - before;
    }
    unsigned crossing = 0;   /* per frame */
    for (unsigned k = 0; k < ENTRIES; k++)
        for (unsigned f = 0; f < 3; f++) {
            Piece p[128];
            for (unsigned i = 0, n = burst_pieces(f, p); i < n; i++) {
                unsigned o = BASE + k * STRIDE + (f ? 0x5c : 0) + p[i].off;
                crossing += o / 4096 != (o + p[i].bytes - 1) / 4096;
            }
        }
    CK(ok && !memcmp(t.shadow, direct, 16384), "burst24: by-hand / promoted bytes match the writable run");
    cpu_stats st;
    cpu_aot_stats(a, &st);
    printf("BYHAND_BURST24 faults=%u tail_faults(last %u frames)=%u (4k-crossing pieces %u/frame) helper_calls=%u helper_done=%u align_patches=%llu "
           "bp_promoted=%llu scalar_promoted=%llu\n", t.faults, TAIL, tail_faults, crossing, t.calls, t.done,
           (unsigned long long)st.align_patches, (unsigned long long)st.bp_promoted, (unsigned long long)st.scalar_promoted);
    int held = crossing >= 1 && tail_faults == crossing * TAIL;
    CK(crossing >= 1, "burst24: the 0x31c stride must put a piece across 4 KiB");
    CK(held, "burst24: %u by-hand faults in the last %u frames, want %u (4 KiB-crossing pieces only)", tail_faults, TAIL,
       crossing * TAIL);
    CK(st.scalar_stub_failed == 0, "burst24: %llu failed scalar stubs", (unsigned long long)st.scalar_stub_failed);
    CK(!mprotect(DATA, 16384, PROT_READ | PROT_WRITE), "burst24 unprotect");
    cpu_ctx_destroy(c);
    cpu_aot_destroy(a);
}

/* A register-to-register MOVQ and PHMINPOSUW clear bits 64..127 of the target; the VEX forms clear 128..255 too, the SSE forms keep them.
 * FPCR.NEP is on in translated code: a scalar float instruction of the Mac may then keep the upper half of its target. */
static void test_movq_upper(void) {
    static const struct { const char *name; uint8_t b[6]; uint8_t n; int d, s; bool vex, min; } T[] = {
        { "vmovq xmm0,xmm0 (7E)", { 0xC5, 0xFA, 0x7E, 0xC0 }, 4, 0, 0, true, false },
        { "vmovq xmm0,xmm1 (7E)", { 0xC5, 0xFA, 0x7E, 0xC1 }, 4, 0, 1, true, false },
        { "vmovq xmm0,xmm0 (D6)", { 0xC5, 0xF9, 0xD6, 0xC0 }, 4, 0, 0, true, false },
        { "vmovq xmm0,xmm1 (D6)", { 0xC5, 0xF9, 0xD6, 0xC8 }, 4, 0, 1, true, false },
        { "movq xmm0,xmm0 (7E)", { 0xF3, 0x0F, 0x7E, 0xC0 }, 4, 0, 0, false, false },
        { "movq xmm0,xmm1 (7E)", { 0xF3, 0x0F, 0x7E, 0xC1 }, 4, 0, 1, false, false },
        { "movq xmm0,xmm1 (D6)", { 0x66, 0x0F, 0xD6, 0xC8 }, 4, 0, 1, false, false },
        { "vphminposuw xmm0,xmm0", { 0xC4, 0xE2, 0x79, 0x41, 0xC0 }, 5, 0, 0, true, true },
        { "vphminposuw xmm0,xmm1", { 0xC4, 0xE2, 0x79, 0x41, 0xC1 }, 5, 0, 1, true, true },
        { "phminposuw xmm0,xmm1", { 0x66, 0x0F, 0x38, 0x41, 0xC1 }, 5, 0, 1, false, true },
    };
    enum { N = sizeof T / sizeof *T };
    cpu_aot *a = cpu_aot_create(&(cpu_config){ .cache_size = 32u << 20, .tso = CPU_TSO_ELIDED, .tso_rcpc = true, .tso_split_vec = true }, NULL);
    CK(a != NULL, "create");
    if (!a) return;
    uint8_t *code = ARENA + 0x40000, *p = code, *fn[N];
    for (int i = 0; i < N; i++) { fn[i] = p; memcpy(p, T[i].b, T[i].n); p += T[i].n; *p++ = 0xC3; }
    cpu_aot_add_code(a, (uint64_t)code, (size_t)(p - code), 0, NULL, 0);
    cpu_ctx *c = cpu_ctx_create(a);
    cpu_error e;
    for (int i = 0; i < N; i++) {
        /* a signalling NaN and a denormal as the low half: a move must not touch them */
        static const uint64_t low[3] = { 0x7FF0000000000001ull, 0x0000000000000003ull, 0x4008123456789ABCull };
        for (int k = 0; k < 3; k++) {
            cpu_ymm r[2], out;
            r[0] = (cpu_ymm){ .u64 = { 0x1111222233334444ull, 0xDEADBEEFCAFEF00Dull, 0xA5A5A5A5A5A5A5A5ull, 0x5A5A5A5A5A5A5A5Aull } };
            r[1] = (cpu_ymm){ .u64 = { low[k], 0x8877665544332211ull, 0x0123456789ABCDEFull, 0xFEDCBA9876543210ull } };
            if (T[i].s == 0) r[0].u64[0] = low[k];
            cpu_ctx_set_ymm(c, 0, &r[0]); cpu_ctx_set_ymm(c, 1, &r[1]);
            cpu_ctx_gpr(c)[CPU_RSP] = STK(0);
            CK(cpu_call(c, (uint64_t)fn[i], &e) == CPU_OK, "%s: %s", T[i].name, e.msg);
            cpu_ctx_get_ymm(c, 0, &out);
            uint64_t want = r[T[i].s].u64[0];
            if (T[i].min) {
                uint16_t w[8]; memcpy(w, &r[T[i].s], 16);
                unsigned m = 0; for (unsigned j = 1; j < 8; j++) if (w[j] < w[m]) m = j;
                want = w[m] | (uint64_t)m << 16;
            }
            CK(out.u64[0] == want, "%s: low half %016llx, wanted %016llx", T[i].name, (unsigned long long)out.u64[0], (unsigned long long)want);
            CK(out.u64[1] == 0, "%s: bits 64..127 are %016llx, wanted 0", T[i].name, (unsigned long long)out.u64[1]);
            CK(out.u64[2] == (T[i].vex ? 0 : r[0].u64[2]) && out.u64[3] == (T[i].vex ? 0 : r[0].u64[3]), "%s: bits 128..255", T[i].name);
        }
    }
    cpu_ctx_destroy(c); cpu_aot_destroy(a);

    /* The control: with FPCR as cpu_ctx_set_mxcsr makes it (AH|NEP), FABS keeps the upper half of its target and FMOV clears it. */
    uint64_t lo_hi[2] = { 1, 0xDEADBEEFCAFEF00Dull }, abs_hi, mov_hi, old;
    __asm__ volatile("mrs %[o], fpcr\n\tmsr fpcr, %[n]\n\tisb\n\t"
                     "ldr q0, [%[p]]\n\tldr q1, [%[p]]\n\tfabs d0, d0\n\tfmov d1, d1\n\t"
                     "mov %[a], v0.d[1]\n\tmov %[m], v1.d[1]\n\tmsr fpcr, %[o]\n\tisb"
                     : [o] "=&r"(old), [a] "=&r"(abs_hi), [m] "=&r"(mov_hi)
                     : [n] "r"((uint64_t)6), [p] "r"(lo_hi) : "v0", "v1", "memory");
    CK(abs_hi == lo_hi[1], "control: NEP is not in force, FABS left %016llx", (unsigned long long)abs_hi);
    CK(mov_hi == 0, "FMOV Dd,Dn keeps the upper half under NEP: %016llx", (unsigned long long)mov_hi);
}

static void test_register_effects(void) {
    cpu_aot *a = cpu_aot_create(&(cpu_config){ .tso = CPU_TSO_ELIDED, .no_abi = true }, NULL);
    uint8_t *p = ARENA;
    uint64_t base = (uint64_t)p;
    const uint32_t pd[] = { 0, 11, 0x201 };
    memcpy(p + 0x200, pd, sizeof pd);
    memcpy(p, "\x50\x48\x8b\x04\x24\x58\xc3", 7);
    memcpy(p + 16, "\x0f\xb1\xc8\xc3", 4);  /* cmpxchg eax, ecx */
    memcpy(p + 32, "\x39\xc9\xc5\xf8\x28\xf1\xeb\x08", 8);  /* cmp ecx, ecx and clear the upper half of ymm6 before jumping to the thunk */
    const uint8_t ops[] = { 0x50, 0x58, 0x9c, 0x9d, 0xc9 };
    for (unsigned i = 0; i < sizeof ops; i++) {
        uint8_t *q = p + 64 + 32 * i;
        uint64_t sp = (uint64_t)DATA + (i == 4 ? 0x908 : i & 1 ? 0x7f8 : 0x808);
        memcpy(q, "\x49\x89\xe3\x48\xbc", 5);  /* Save rsp in r11 and set a temporary stack. */
        if (i == 4) q[4] = 0xbd;
        memcpy(q + 5, &sp, 8);
        q[13] = ops[i];
        memcpy(q + 14, "\xc4\xe2\x58\xf7\xc1\x4c\x89\xdc\xc3", 9);  /* bextr eax, ecx, esp and restore rsp */
        if (i == 4) q[16] = 0x50;  /* ebp */
    }
    cpu_aot_add_code(a, base, 256, base, pd, 1);
    cpu_ctx *c = cpu_ctx_create(a);
    uint64_t *g = cpu_ctx_gpr(c);
    cpu_error e;
    cpu_stats st;
    CK(cpu_aot_compile(a, base, &e) == CPU_OK, "odd unwind address");
    cpu_aot_stats(a, &st);
    CK(st.mem_total && !st.mem_elided, "indirect unwind row used a private stack");
    g[CPU_RSP] = STK(0); g[CPU_RCX] = 0xabcdef0112345678ull;
    CK(cpu_call(c, base + 16, &e) == CPU_OK && g[CPU_RAX] == 0x12345678, "cmpxchg zero extension");
    CK(cpu_aot_add_thunk2(a, base + 48, th_noop, NULL) == CPU_OK, "add no_abi thunk");
    cpu_ymm y = { .u64 = { 0, 0, 1, 1 } };
    cpu_ctx_set_ymm(c, 6, &y); cpu_ctx_set_flags(c, 0);
    CK(cpu_call(c, base + 32, &e) == CPU_OK && (cpu_ctx_flags(c) & CPU_ZF), "flags at thunk");
    cpu_ctx_get_ymm(c, 6, &y);
    CK(!y.u64[2] && !y.u64[3], "ymm6 at thunk");
    *(uint64_t *)(DATA + 0x908) = 0x800;
    for (unsigned i = 0; i < sizeof ops; i++)
        CK(cpu_call(c, base + 64 + 32 * i, &e) == CPU_OK && g[CPU_RAX] == 0x78, "bextr after %02x", ops[i]);
    cpu_ctx_destroy(c);
    cpu_aot_destroy(a);
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    arena_init();
    if (argc > 1 && !strcmp(argv[1], "--movq")) {
        test_movq_upper();
        printf("HOT_OPT --movq: %d passed, %d failed\n", g_ok, g_fail);
        return g_fail != 0;
    }
    if (argc > 1 && !strcmp(argv[1], "--neg")) {
        /* Planted: the embedder refuses unaligned accesses. The bound on the faults must not hold. */
        int held = test_byhand_burst(true);
        printf("HOT_OPT --neg: fault bound %s under the old contract (%s)\n", held ? "HELD" : "broken",
               held ? "FAIL: the test does not discriminate" : "ok");
        return held || g_fail != 0;
    }
    test_hot_store();
    test_byhand_burst(false);
    test_byhand_burst24();
    test_hot_scalar();
    test_vec_bitexact();
    test_movq_upper();
    test_flags_and_riprel_and_offsets();
    test_review_fixes();
    test_register_effects();
    test_pieces();
    run_benchmarks();
    printf("HOT_OPT: %d passed, %d failed\n", g_ok, g_fail);
    return g_fail != 0;
}
