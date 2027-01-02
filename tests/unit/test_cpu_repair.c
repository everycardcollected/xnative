/* Loads and stores that cross a 16-byte line (aot_fault.c, repairs): right values, x86's memory order between threads, no value half
 * done that was whole before, page edges, LOCK operations, and places that were moved out of line for protected pages (scalar stubs).
 * --hw: plain code under the processor's own x86 order (needs a process signed for it: runs/research/second-opinions/x86-order/behind.sh).
 * The usual run tests that code's values, faults and refusals with the system's call stood in for. */
#define _DARWIN_C_SOURCE
#include "cpu_aot.h"
#include <pthread.h>
#include <pthread/qos.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

static int g_ok, g_fail;
#define CK(cond, ...) do { \
    if (cond) g_ok++; \
    else if (++g_fail <= 40) { printf("FAIL [%s:%d]: ", __func__, __LINE__); printf(__VA_ARGS__); printf("\n"); } \
} while (0)
#define ARENA ((uint8_t *)0x9100000000ull)
#define ARENA_SZ (64u << 20)
#define DATA (ARENA + (16u << 20))          /* 32 MiB of game memory */
#define STK(t) ((uint64_t)(ARENA + ARENA_SZ - 65536ull * (unsigned)(2 + 4 * (t))))
#define PAGE 16384u
static uint64_t rnd(void) { static uint64_t s = 88172645463325252ull; s ^= s << 13; s ^= s >> 7; s ^= s << 17; return s; }
static bool g_hw;                            /* the tests below use the plain code of CPU_TSO_HW */
#define SOFT (g_hw ? CPU_TSO_HW : CPU_TSO_ELIDED)

static cpu_aot *mk(cpu_tso_mode tso) {
    cpu_aot *a = cpu_aot_create(&(cpu_config){ .tso = tso, .tso_rcpc = true, .tso_split_vec = true, .no_abi = true }, NULL);
    if (!a) { printf("no translator\n"); exit(2); }
    return a;
}

/* 1. values, flags, registers, neighbours */
/* Each form is one instruction between a CMP and three SETcc. rcx: base, rdx: value, r8 and r9: compared. D: where the displacement goes. */
typedef struct { const char *name; uint8_t b[12]; uint8_t n, disp, dsz, bytes; bool load; enum { R_AX, R_CX, R_X1, R_Y1, V_DX, V_CX, V_IMM, V_ZERO, V_X1, V_Y1, V_ADD } reg; bool idx; } Form;
static const Form forms[] = {
    { "mov rax,[rcx+d8]", { 0x48, 0x8B, 0x41 }, 4, 3, 1, 8, true, R_AX, false },
    { "mov eax,[rcx+d8]", { 0x8B, 0x41 }, 3, 2, 1, 4, true, R_AX, false },
    { "movzx eax,word [rcx+d8]", { 0x0F, 0xB7, 0x41 }, 4, 3, 1, 2, true, R_AX, false },
    { "mov rcx,[rcx+d8]", { 0x48, 0x8B, 0x49 }, 4, 3, 1, 8, true, R_CX, false },
    { "mov ecx,[rcx+d8]", { 0x8B, 0x49 }, 3, 2, 1, 4, true, R_CX, false },
    { "mov rax,[rcx]", { 0x48, 0x8B, 0x01 }, 3, 0, 0, 8, true, R_AX, false },
    { "mov rax,[rcx+d32]", { 0x48, 0x8B, 0x81 }, 7, 3, 4, 8, true, R_AX, false },
    { "mov rax,[rcx+rdi*4+d8]", { 0x48, 0x8B, 0x44, 0xB9 }, 5, 4, 1, 8, true, R_AX, true },
    { "vmovss xmm1,[rcx+d8]", { 0xC5, 0xFA, 0x10, 0x49 }, 5, 4, 1, 4, true, R_X1, false },
    { "vmovsd xmm1,[rcx+d8]", { 0xC5, 0xFB, 0x10, 0x49 }, 5, 4, 1, 8, true, R_X1, false },
    { "vmovups xmm1,[rcx+d8]", { 0xC5, 0xF8, 0x10, 0x49 }, 5, 4, 1, 16, true, R_X1, false },
    { "vmovups ymm1,[rcx+d8]", { 0xC5, 0xFC, 0x10, 0x49 }, 5, 4, 1, 32, true, R_Y1, false },
    { "mov [rcx+d8],rdx", { 0x48, 0x89, 0x51 }, 4, 3, 1, 8, false, V_DX, false },
    { "mov [rcx+d8],edx", { 0x89, 0x51 }, 3, 2, 1, 4, false, V_DX, false },
    { "mov [rcx+d8],dx", { 0x66, 0x89, 0x51 }, 4, 3, 1, 2, false, V_DX, false },
    { "mov [rcx+d8],dl", { 0x88, 0x51 }, 3, 2, 1, 1, false, V_DX, false },
    { "mov [rcx+d8],rcx", { 0x48, 0x89, 0x49 }, 4, 3, 1, 8, false, V_CX, false },
    { "mov qword [rcx+d8],imm", { 0x48, 0xC7, 0x41, 0, 0x78, 0x56, 0x34, 0xF2 }, 8, 3, 1, 8, false, V_IMM, false },
    { "mov qword [rcx+d8],0", { 0x48, 0xC7, 0x41, 0, 0, 0, 0, 0 }, 8, 3, 1, 8, false, V_ZERO, false },
    { "mov [rcx],rdx", { 0x48, 0x89, 0x11 }, 3, 0, 0, 8, false, V_DX, false },
    { "mov [rcx+d32],rdx", { 0x48, 0x89, 0x91 }, 7, 3, 4, 8, false, V_DX, false },
    { "mov [rcx+rdi*4+d8],rdx", { 0x48, 0x89, 0x54, 0xB9 }, 5, 4, 1, 8, false, V_DX, true },
    { "vmovss [rcx+d8],xmm1", { 0xC5, 0xFA, 0x11, 0x49 }, 5, 4, 1, 4, false, V_X1, false },
    { "vmovsd [rcx+d8],xmm1", { 0xC5, 0xFB, 0x11, 0x49 }, 5, 4, 1, 8, false, V_X1, false },
    { "vmovups [rcx+d8],xmm1", { 0xC5, 0xF8, 0x11, 0x49 }, 5, 4, 1, 16, false, V_X1, false },
    { "vmovups [rcx+d8],ymm1", { 0xC5, 0xFC, 0x11, 0x49 }, 5, 4, 1, 32, false, V_Y1, false },
    { "vmovups [rcx+d32],ymm1", { 0xC5, 0xFC, 0x11, 0x89 }, 8, 4, 4, 32, false, V_Y1, false },
    { "add [rcx+d8],rdx", { 0x48, 0x01, 0x51 }, 4, 3, 1, 8, false, V_ADD, false },
};
enum { NF = sizeof forms / sizeof forms[0] };
static const int disp8[] = { 0, 1, 4, 8, 12, 24, 100, 119, 120, 121, 124, 125, 127, -1, -4, -8, -100, -128 };
static const int disp32[] = { 0x80, 0xF8, 0xF9, 0xFC, 0xFF, 0x100, 0x7FFC, 0x12344, -0x84, -0xFC, -0x104, -0x10004 };
static bool g_nofault; static _Atomic unsigned g_faults;
static cpu_fault_action no_fault(void *u, cpu_fault *f) { (void)u; (void)f; g_faults++; return CPU_FAULT_TITLE; }

static void values(cpu_tso_mode tso) {
    cpu_aot *a = mk(tso);
    cpu_aot_set_fault_cb(a, no_fault, NULL); g_faults = 0; g_nofault = true;
    uint8_t *code = ARENA + 0x10000; size_t nsite = 0;
    enum { SLOT = 48, ND = 18 };
    for (int f = 0; f < NF; f++) for (int d = 0; d < ND; d++) {
        uint8_t *p = code + (size_t)(f * ND + d) * SLOT; const Form *F = &forms[f];
        const int off = F->dsz == 4 ? disp32[d % 12] : F->dsz ? disp8[d] : 0;
        memcpy(p, "\x4D\x39\xC8", 3); p += 3;                       /* cmp r8,r9 */
        memcpy(p, F->b, F->n); if (F->dsz == 1) p[F->disp] = (uint8_t)off; else if (F->dsz == 4) memcpy(p + F->disp, &off, 4);
        p += F->n;
        memcpy(p, "\x41\x0F\x92\xC2\x41\x0F\x94\xC3\x40\x0F\x9C\xC6\xC3", 13);   /* setb r10b; sete r11b; setl sil; ret */
        nsite++;
    }
    cpu_aot_add_code(a, (uint64_t)code, nsite * SLOT, 0, NULL, 0);
    cpu_ctx *c = cpu_ctx_create(a); uint64_t *g = cpu_ctx_gpr(c);
    uint8_t *win = DATA + (1u << 20) - 256;                          /* the window has a 16 KiB page border in its middle, and lines of every size */
    static uint8_t want[512];
    unsigned wrong = 0;
    for (int it = 0; it < 90000; it++) {
        const int f = (int)(rnd() % NF), d = (int)(rnd() % ND); const Form *F = &forms[f];
        const int off = F->dsz == 4 ? disp32[d % 12] : F->dsz ? disp8[d] : 0;
        const unsigned o = rnd() & 1 ? 200 + (unsigned)(rnd() % 80) : 64 + (unsigned)(rnd() % 300);
        for (int i = 0; i < 64; i++) { const uint64_t v = rnd(); memcpy(win + 8 * i, &v, 8); }
        memcpy(want, win, 512);
        cpu_ymm y1 = { .u64 = { rnd(), rnd(), rnd(), rnd() } }, got;
        const uint64_t rdi = F->idx ? rnd() % 1000 : rnd(), ea = (uint64_t)win + o, base = ea - (uint64_t)(int64_t)off - (F->idx ? rdi * 4 : 0), dx = rnd(), r8 = rnd() % 5 ? rnd() : 7, r9 = r8 == 7 ? 7 : rnd();
        g[CPU_RAX] = rnd(); g[CPU_RCX] = base; g[CPU_RDX] = dx; g[CPU_RDI] = rdi; g[CPU_RSI] = 0; g[CPU_R8] = r8; g[CPU_R9] = r9; g[CPU_R10] = g[CPU_R11] = 0; g[CPU_RSP] = STK(0);
        cpu_ctx_set_ymm(c, 1, &y1);
        uint8_t v[32] = { 0 }; const int64_t imm = (int32_t)0xF2345678;
        switch (F->reg) {
        case V_DX: memcpy(v, &dx, 8); break;
        case V_CX: memcpy(v, &base, 8); break;
        case V_IMM: memcpy(v, &imm, 8); break;
        case V_X1: case V_Y1: memcpy(v, &y1, 32); break;
        case V_ADD: { uint64_t m; memcpy(&m, want + o, 8); m += dx; memcpy(v, &m, 8); break; }
        default: break;
        }
        if (!F->load) memcpy(want + o, v, F->bytes);
        cpu_error e; const cpu_status st = cpu_call(c, (uint64_t)code + (uint64_t)(f * ND + d) * SLOT, &e);
        uint8_t r[32] = { 0 }; memcpy(r, want + o, F->bytes);
        bool ok = st == CPU_OK && !memcmp(win, want, 512);
        if (F->load) {
            cpu_ctx_get_ymm(c, 1, &got);
            if (F->reg == R_AX || F->reg == R_CX) ok &= !memcmp(&g[F->reg == R_AX ? CPU_RAX : CPU_RCX], r, 8);
            else ok &= !memcmp(&got, r, 32);
        }
        if (F->reg != R_CX) ok &= g[CPU_RCX] == base;
        ok &= g[CPU_RDX] == dx && g[CPU_RDI] == rdi && g[CPU_RSP] == STK(0);
        if (F->reg != V_ADD) ok &= (g[CPU_R10] & 255) == (r8 < r9) && (g[CPU_R11] & 255) == (r8 == r9) && (g[CPU_RSI] & 255) == ((int64_t)r8 < (int64_t)r9);
        if (!ok && wrong++ < 8) printf("  wrong: %s d=%d at %u (line %u), %s\n", F->name, off, o, (unsigned)(ea & 63), st ? e.msg : "value");
        g_ok++;
    }
    cpu_stats st; cpu_aot_stats(a, &st);
    CK(!wrong, "values %s: %u of 90000 wrong", "fast", wrong);
    CK(!g_faults, "values: %u faults reached the callback", g_faults);
    if (tso == CPU_TSO_HW) CK(!st.align_patches, "plain code has nothing to repair");
    else CK(st.align_patches > 300 && st.align_kind[0][1] && st.align_kind[0][2] && st.align_kind[0][3] && st.align_kind[1][1] && st.align_kind[1][2] && st.align_kind[1][3] && st.align_kind[2][3], "every kind of place was repaired");
    printf("values, %s, tso %d: %u wrong of 90000; places repaired: loads %llu/%llu/%llu, stores %llu/%llu/%llu, halves %llu\n", "fast", tso, wrong, (unsigned long long)st.align_kind[0][1], (unsigned long long)st.align_kind[0][2],
           (unsigned long long)st.align_kind[0][3], (unsigned long long)st.align_kind[1][1], (unsigned long long)st.align_kind[1][2], (unsigned long long)st.align_kind[1][3], (unsigned long long)st.align_kind[2][3]);
    /* push and pop with a stack at any address: ordered in strict mode */
    uint8_t *pp = ARENA + 0x90000; memcpy(pp, "\x4C\x29\xCC\x52\x51\x58\x41\x5A\x4C\x01\xCC\xC3", 12);   /* sub rsp,r9; push rdx; push rcx; pop rax; pop r10; add rsp,r9; ret */
    cpu_aot_add_code(a, (uint64_t)pp, 12, 0, NULL, 0);
    unsigned bad = 0;
    for (int i = 0; i < 400; i++) {
        const uint64_t dx = rnd(), cx = rnd();
        g[CPU_RSP] = STK(0); g[CPU_RDX] = dx; g[CPU_RCX] = cx; g[CPU_R9] = rnd() % 64;
        bad += cpu_call(c, (uint64_t)pp, NULL) != CPU_OK || g[CPU_RAX] != cx || g[CPU_R10] != dx || g[CPU_RSP] != STK(0);
    }
    CK(!bad, "push and pop at any stack: %u wrong", bad);
    cpu_ctx_destroy(c); cpu_aot_destroy(a);
}

/* 2. order between threads */
/* writer(rcx: addresses of the first stores, rdx: of the second, r8: value, r9: how many): stores first, then second. */
static const char w8[] = "\x4e\x8b\x54\xc9\xf8\x4e\x8b\x5c\xca\xf8\x4d\x89\x02\x4d\x89\x03\x49\xff\xc9\x75\xeb\xc3";
/* reader: loads the second, then the first. rax: how often either half of the second was new; rdx: how often the first was then not all new.
 * mov r10,[rcx+r9*8-8]; mov r11,[rdx+r9*8-8]; mov r11,[r11]; mov r10,[r10]; cmp r11d,r8d; je 2f; mov rsi,r11; shr rsi,32; cmp esi,r8d; jne 3f;
 * 2: inc rax; cmp r10,r8; mov edi,0; setne dil; add rbx,rdi; 3: dec r9; jnz */
static const char r8_[] = "\x53\x56\x57\x31\xc0\x31\xdb\x4e\x8b\x54\xc9\xf8\x4e\x8b\x5c\xca\xf8\x4d\x8b\x1b\x4d\x8b\x12\x45\x39\xc3\x74\x0c\x4c\x89\xde\x48\xc1\xee\x20\x44\x39\xc6\x75\x12"
                          "\x48\xff\xc0\x4d\x39\xc2\xbf\x00\x00\x00\x00\x40\x0f\x95\xc7\x48\x01\xfb\x49\xff\xc9\x75\xc8\x48\x89\xda\x5f\x5e\x5b\xc3";
/* The writer with both values taken from xmm1: each store goes in two halves. */
static const char wv[] = "\x4e\x8b\x54\xc9\xf8\x4e\x8b\x5c\xca\xf8\xc4\xc1\x78\x11\x0a\xc4\xc1\x78\x11\x0b\x49\xff\xc9\x75\xe7\xc3";   /* vmovups [r10],xmm1; vmovups [r11],xmm1 */
enum { L = 1024 };
typedef struct { cpu_aot *a; int id; uint64_t *first, *second; uint64_t rounds; uint8_t *wfn, *rfn; uint64_t seen, bad; } Mp;
static atomic_int g_go, g_done;
static uint32_t perm(uint32_t i) { return (i * 421u + 77u) & (L - 1); }
static void qos(pthread_attr_t *at) { pthread_attr_init(at); pthread_attr_set_qos_class_np(at, QOS_CLASS_USER_INTERACTIVE, 0); }
static uint64_t both(uint64_t r) { return r | r << 32; }
static void *mp_writer(void *p) {
    Mp *m = p; cpu_ctx *c = cpu_ctx_create(m->a); uint64_t *g = cpu_ctx_gpr(c);
    for (uint64_t r = 1; r <= m->rounds; r++) {
        while (atomic_load(&g_go) != (int)r) {}
        cpu_ymm y = { .u64 = { both(r), both(r), 0, 0 } }; cpu_ctx_set_ymm(c, 1, &y);
        g[CPU_RCX] = (uint64_t)m->first; g[CPU_RDX] = (uint64_t)m->second; g[CPU_R8] = both(r); g[CPU_R9] = L; g[CPU_RSP] = STK(1);
        if (cpu_call(c, (uint64_t)m->wfn, NULL) != CPU_OK) abort();
        atomic_store(&g_done, (int)r);
    }
    cpu_ctx_destroy(c); return NULL;
}
static void *mp_reader(void *p) {
    Mp *m = p; cpu_ctx *c = cpu_ctx_create(m->a); uint64_t *g = cpu_ctx_gpr(c);
    for (uint64_t r = 1; r <= m->rounds; r++) {
        for (int i = 0; i < L; i++) { volatile uint8_t *x = (volatile uint8_t *)m->first[i]; x[32] = (uint8_t)r; }   /* the lines are this thread's: the writer has to fetch them */
        atomic_store(&g_go, (int)r);
        int last;
        do {
            last = atomic_load(&g_done) == (int)r;
            g[CPU_RCX] = (uint64_t)m->first; g[CPU_RDX] = (uint64_t)m->second; g[CPU_R8] = both(r); g[CPU_R9] = L; g[CPU_RSP] = STK(2);
            if (cpu_call(c, (uint64_t)m->rfn, NULL) != CPU_OK) abort();
            m->seen += g[CPU_RAX]; m->bad += g[CPU_RDX];
        } while (!last);
    }
    cpu_ctx_destroy(c); return NULL;
}
static uint64_t *g_first, *g_second;
static void mp_places(unsigned o1, unsigned o2) {      /* first stores in lines of their own, in another order than the second ones */
    uint8_t *x = DATA + (4u << 20), *y = DATA + (8u << 20);
    memset(x, 0, L * 256); memset(y, 0, L * 256);
    for (uint32_t i = 0; i < L; i++) { g_first[i] = (uint64_t)(x + 256 * perm(i) + o1); g_second[i] = (uint64_t)(y + 256 * i + o2); }
}
static Mp mp_run(cpu_aot *a, uint8_t *wfn, uint8_t *rfn, uint64_t rounds) {
    Mp m = { .a = a, .first = g_first, .second = g_second, .rounds = rounds, .wfn = wfn, .rfn = rfn };
    pthread_t t[2]; pthread_attr_t at; qos(&at); atomic_store(&g_go, 0); atomic_store(&g_done, 0);
    pthread_create(&t[0], &at, mp_writer, &m); pthread_create(&t[1], &at, mp_reader, &m); pthread_join(t[0], NULL); pthread_join(t[1], NULL);
    return m;
}
/* first, second: where in a 128-byte line. x86 never shows a new second with an old first. */
static const struct { unsigned first, second; const char *n; } places[] = {
    { 0, 12, "second across 16" }, { 0, 60, "second across 64" }, { 0, 124, "second across 128" }, { 12, 0, "first across 16" }, { 60, 0, "first across 64" }, { 124, 0, "first across 128" },
    { 60, 60, "both across 64" }, { 12, 124, "across 16, across 128" }, { 0, 61, "second across 64, odd" }, { 59, 0, "first across 64, odd" }, { 14, 62, "both, even" }, { 0, 0, "none" },
};
/* promote: every store and load site has first been moved into a scalar stub by faults on a protected page. */
static uint8_t *g_alias; static _Atomic uint64_t g_hands;
static cpu_fault_action by_hand(void *u, cpu_fault *f) { (void)u; if (f->addr < (uint64_t)DATA || f->addr >= (uint64_t)DATA + PAGE) return CPU_FAULT_TITLE; g_hands++; f->hand = g_alias + (f->addr - (uint64_t)DATA); return CPU_FAULT_BY_HAND; }
static bool try_scalar(void *u, uint64_t addr, unsigned bytes, bool write, void (*perform)(void *, void *), void *arg) {
    (void)u; (void)write; if (addr < (uint64_t)DATA || addr + bytes > (uint64_t)DATA + PAGE) return false;
    perform(arg, g_alias + (addr - (uint64_t)DATA)); return true;
}
static void promote(cpu_aot *a, uint8_t *wfn, uint8_t *rfn, bool odd) {
    static uint64_t p1[64], p2[64];
    for (int i = 0; i < 64; i++) { p1[i] = (uint64_t)DATA + (uint64_t)(i * 192) + (odd && !(i & 3) ? 12 : 0); p2[i] = p1[i] + 96; }
    CK(!mprotect(DATA, PAGE, PROT_NONE), "protect");
    cpu_ctx *c = cpu_ctx_create(a); uint64_t *g = cpu_ctx_gpr(c);
    for (int k = 0; k < 4; k++) for (int w = 0; w < 2; w++) {
        g[CPU_RCX] = (uint64_t)p1; g[CPU_RDX] = (uint64_t)p2; g[CPU_R8] = 0x1111; g[CPU_R9] = 64; g[CPU_RSP] = STK(0);
        CK(cpu_call(c, (uint64_t)(w ? wfn : rfn), NULL) == CPU_OK, "promotion run");
    }
    cpu_ctx_destroy(c);
    CK(!mprotect(DATA, PAGE, PROT_READ | PROT_WRITE), "unprotect");
}
static uint64_t order(bool promoted, bool vec, uint64_t rounds, bool report) {
    uint64_t bad = 0, seen = 0; char line[256] = "";
    for (unsigned p = 0; p < sizeof places / sizeof places[0]; p++) {
        cpu_aot *a = cpu_aot_create(&(cpu_config){ .tso = SOFT, .tso_rcpc = true, .tso_split_vec = true, .no_abi = true, .try_scalar = promoted ? try_scalar : NULL }, NULL);
        cpu_aot_set_fault_cb(a, by_hand, NULL);
        uint8_t *code = ARENA + 0xA0000, *wfn = code, *rfn = code + 128;
        memcpy(wfn, vec ? wv : w8, vec ? sizeof wv : sizeof w8); memcpy(rfn, r8_, sizeof r8_);
        cpu_aot_add_code(a, (uint64_t)code, 256, 0, NULL, 0);
        if (promoted) promote(a, wfn, rfn, p & 1);
        mp_places(places[p].first, places[p].second);
        const Mp m = mp_run(a, wfn, rfn, rounds);
        cpu_stats st; cpu_aot_stats(a, &st);
        bad += m.bad; seen += m.seen;
        if (m.bad && strlen(line) < 180) snprintf(line + strlen(line), sizeof line - strlen(line), " %s: %llu;", places[p].n, (unsigned long long)m.bad);
        if (report) CK(!m.bad && m.seen > rounds * L / 2, "%s%s%s, %s: %llu wrong orders, %llu new values seen", "fast", promoted ? ", promoted" : "", vec ? ", vectors" : "", places[p].n, (unsigned long long)m.bad, (unsigned long long)m.seen);
        if (promoted) CK(st.scalar_promoted >= 4, "promoted: %llu places", (unsigned long long)st.scalar_promoted);
        cpu_aot_destroy(a);
    }
    printf("order, %s%s%s: %llu wrong of %llu new values seen%s%s\n", "fast", promoted ? ", places promoted" : "", vec ? ", vectors" : "", (unsigned long long)bad, (unsigned long long)seen, bad ? " |" : "", line);
    return bad;
}

/* 3. a LOCK operation is a full barrier, in line and promoted */
/* mov r10,[rcx+r9*8-8]; mov r11,[rdx+r9*8-8]; mov eax,1; (lock xadd | mov) [r10],rax; mov rax,[r11]; mov [r8+r9*8-8],rax; dec r9; jnz; ret */
static const char sbl[] = "\x4e\x8b\x54\xc9\xf8\x4e\x8b\x5c\xca\xf8\xb8\x01\x00\x00\x00\xf0\x49\x0f\xc1\x02\x49\x8b\x03\x4b\x89\x44\xc8\xf8\x49\xff\xc9\x75\xdf\xc3";
static const char sbp[] = "\x4e\x8b\x54\xc9\xf8\x4e\x8b\x5c\xca\xf8\xb8\x01\x00\x00\x00\x49\x89\x02\x49\x8b\x03\x4b\x89\x44\xc8\xf8\x49\xff\xc9\x75\xe1\xc3";
typedef struct { cpu_aot *a; int id; uint64_t *own, *other, *res; uint8_t *fn; uint64_t rounds; } Sb;
static atomic_int g_sb[2];
static void *sb_thread(void *p) {
    Sb *s = p; cpu_ctx *c = cpu_ctx_create(s->a); uint64_t *g = cpu_ctx_gpr(c);
    for (uint64_t r = 1; r <= s->rounds; r++) {
        if (s->id == 0) for (int i = 0; i < L; i++) *(uint64_t *)s->own[i] = *(uint64_t *)s->other[i] = 0;
        atomic_store(&g_sb[s->id], (int)(3 * r)); while (atomic_load(&g_sb[!s->id]) < (int)(3 * r)) {}   /* 3 r: the places are zero again */
        g[CPU_RCX] = (uint64_t)s->own; g[CPU_RDX] = (uint64_t)s->other; g[CPU_R8] = (uint64_t)s->res; g[CPU_R9] = L; g[CPU_RSP] = STK(1 + s->id);
        if (cpu_call(c, (uint64_t)s->fn, NULL) != CPU_OK) abort();
        atomic_store(&g_sb[s->id], (int)(3 * r + 1)); while (atomic_load(&g_sb[!s->id]) < (int)(3 * r + 1)) {}
        if (s->id == 0) { for (int i = 0; i < L; i++) s[2].rounds += !s->res[i] && !s[1].res[i]; }
        atomic_store(&g_sb[s->id], (int)(3 * r + 2)); while (atomic_load(&g_sb[!s->id]) < (int)(3 * r + 2)) {}
    }
    cpu_ctx_destroy(c); return NULL;
}
static uint64_t locked(bool lock, bool promoted, uint64_t rounds) {
    /* without LOCK: the planted case, translated without any order (a store-release and a load-acquire never show it on this processor) */
    cpu_aot *a = cpu_aot_create(&(cpu_config){ .tso = lock ? SOFT : CPU_TSO_NONE, .tso_rcpc = lock, .tso_split_vec = lock, .no_abi = true, .try_scalar = promoted ? try_scalar : NULL }, NULL);
    cpu_aot_set_fault_cb(a, by_hand, NULL);
    uint8_t *fn = ARENA + 0xB0000; memcpy(fn, lock ? sbl : sbp, lock ? sizeof sbl : sizeof sbp);
    cpu_aot_add_code(a, (uint64_t)fn, 128, 0, NULL, 0);
    static uint64_t res[2][L];
    if (promoted) {
        static uint64_t p1[64], p2[64], rs[64]; for (int i = 0; i < 64; i++) { p1[i] = (uint64_t)DATA + (uint64_t)i * 128; p2[i] = p1[i] + 64; }
        CK(!mprotect(DATA, PAGE, PROT_NONE), "protect"); cpu_ctx *c = cpu_ctx_create(a); uint64_t *g = cpu_ctx_gpr(c);
        for (int k = 0; k < 4; k++) { g[CPU_RCX] = (uint64_t)p1; g[CPU_RDX] = (uint64_t)p2; g[CPU_R8] = (uint64_t)rs; g[CPU_R9] = 64; g[CPU_RSP] = STK(0); CK(cpu_call(c, (uint64_t)fn, NULL) == CPU_OK, "promotion run"); }
        cpu_ctx_destroy(c); CK(!mprotect(DATA, PAGE, PROT_READ | PROT_WRITE), "unprotect");
        cpu_stats st; cpu_aot_stats(a, &st); CK(st.scalar_promoted >= 2, "LOCK promoted: %llu places", (unsigned long long)st.scalar_promoted);
    }
    mp_places(0, 0);
    Sb s[3] = { { a, 0, g_first, g_second, res[0], fn, rounds }, { a, 1, g_second, g_first, res[1], fn, rounds }, { 0 } };
    pthread_t t[2]; pthread_attr_t at; qos(&at); atomic_store(&g_sb[0], 0); atomic_store(&g_sb[1], 0);
    for (int i = 0; i < 2; i++) pthread_create(&t[i], &at, sb_thread, &s[i]);
    for (int i = 0; i < 2; i++) pthread_join(t[i], NULL);
    const uint64_t n = s[2].rounds;
    printf("store then load elsewhere, %s%s: neither thread saw the other's store in %llu of %llu\n", lock ? "lock xadd" : "plain mov, no order kept", promoted ? ", promoted" : "", (unsigned long long)n, (unsigned long long)rounds * L);
    /* across 16 bytes a LOCK operation is refused, as before */
    if (lock) {
        cpu_ctx *c = cpu_ctx_create(a); uint64_t *g = cpu_ctx_gpr(c); uint64_t p1 = (uint64_t)DATA + (5u << 20) + 12, p2 = p1 + 100, rs = 0; memset((void *)(p1 - 12), 0x5A, 64); cpu_error e;
        g[CPU_RCX] = (uint64_t)&p1; g[CPU_RDX] = (uint64_t)&p2; g[CPU_R8] = (uint64_t)&rs; g[CPU_R9] = 1; g[CPU_RSP] = STK(0);
        const cpu_status st = cpu_call(c, (uint64_t)fn, &e); bool same = true; for (int i = 0; i < 64; i++) same &= ((uint8_t *)(p1 - 12))[i] == 0x5A;
        CK(st == CPU_ERR_MISALIGNED && same, "lock xadd across 16 bytes: status %d, memory %s", st, same ? "untouched" : "changed");
        cpu_ctx_destroy(c);
    }
    cpu_aot_destroy(a);
    return n;
}

/* 4. nothing half done that was whole before */
static const char t8[] = "\x48\xc7\xc0\xff\xff\xff\xff\x31\xd2\x48\x89\x01\x48\x89\x11\x49\xff\xc9\x75\xf5\xc3";
static const char t4[] = "\xb8\xff\xff\xff\xff\x31\xd2\x89\x01\x89\x11\x49\xff\xc9\x75\xf7\xc3";
static const char t32[] = "\xc5\xf9\x76\xc0\xc4\xe3\x7d\x18\xc0\x01\xc5\xf4\x57\xc9\xc5\xfc\x11\x01\xc5\xfc\x11\x09\x49\xff\xc9\x75\xf3\xc5\xf8\x77\xc3";
typedef struct { cpu_aot *a; uint8_t *fn; uint8_t *at; } Tw; static atomic_int g_stop;
static void *tear_writer(void *p) {
    Tw *w = p; cpu_ctx *c = cpu_ctx_create(w->a); uint64_t *g = cpu_ctx_gpr(c);
    do { g[CPU_RCX] = (uint64_t)w->at; g[CPU_R9] = 20000; g[CPU_RSP] = STK(1); if (cpu_call(c, (uint64_t)w->fn, NULL) != CPU_OK) abort(); } while (!atomic_load(&g_stop));
    cpu_ctx_destroy(c); return NULL;
}
static uint64_t torn(cpu_aot *a, uint8_t *fn, unsigned width, uint8_t *at, uint64_t reads) {   /* width: bytes looked at together, from at on */
    memset((void *)((uintptr_t)at & ~63ull), 0, 192); atomic_store(&g_stop, 0); Tw w = { a, fn, at }; pthread_t t; pthread_attr_t ta; qos(&ta); pthread_create(&t, &ta, tear_writer, &w);
    uint64_t n = 0;
    for (uint64_t i = 0; i < reads; i++) {
        if (width == 8) { uint64_t v; __asm__ volatile("ldur %0,[%1]" : "=r"(v) : "r"(at)); n += v != 0 && v != ~0ull; }
        else { uint32_t v; __asm__ volatile("ldur %w0,[%1]" : "=r"(v) : "r"(at)); n += v != 0 && v != ~0u; }
    }
    atomic_store(&g_stop, 1); pthread_join(t, NULL); return n;
}
static void tearing(void) {
    cpu_aot *a = mk(SOFT); uint8_t *code = ARENA + 0xC0000; memcpy(code, t8, sizeof t8); memcpy(code + 64, t4, sizeof t4); memcpy(code + 128, t32, sizeof t32);
    cpu_aot_add_code(a, (uint64_t)code, 192, 0, NULL, 0); uint8_t *m = DATA + (6u << 20); uint64_t inside = 0, over = 0, el = 0;
    for (unsigned o = 9; o < 16; o++) for (unsigned l = 0; l < 48; l += 16) { const uint64_t n = torn(a, code, 8, m + l + o, 60000); inside += n; CK(!n, "%s: 8 bytes at %u seen half done %llu times", "fast", l + o, (unsigned long long)n); }
    for (unsigned o = 13; o < 16; o++) for (unsigned l = 0; l < 48; l += 16) { const uint64_t n = torn(a, code + 64, 4, m + l + o, 60000); inside += n; CK(!n, "%s: 4 bytes at %u seen half done %llu times", "fast", l + o, (unsigned long long)n); }
    /* a vector at a multiple of 4: each of its eight elements stays whole */
    for (unsigned o = 4; o < 16; o += 4) for (unsigned k = 0; k < 8; k++) { uint8_t *base = m + 1024 + o; uint8_t *fn = code + 128; memset(m + 1024, 0, 128);
        atomic_store(&g_stop, 0); Tw w = { a, fn, base }; pthread_t t; pthread_attr_t ta; qos(&ta); pthread_create(&t, &ta, tear_writer, &w); uint64_t n = 0;
        for (int i = 0; i < 60000; i++) { uint32_t v; __asm__ volatile("ldur %w0,[%1]" : "=r"(v) : "r"(base + 4 * k)); n += v != 0 && v != ~0u; }
        atomic_store(&g_stop, 1); pthread_join(t, NULL); el += n; CK(!n, "%s: element %u of a vector at %u seen half done %llu times", "fast", k, o, (unsigned long long)n); }
    for (int i = 0; i < 20 && !over; i++) over += torn(a, code, 8, m + 60, 200000);
    CK(over, "the check itself: a store across a 64-byte line has to be seen half done");
    printf("half done, %s: %llu inside a 64-byte line, %llu elements of vectors, %llu across one (allowed)\n", "fast", (unsigned long long)inside, (unsigned long long)el, (unsigned long long)over);
    cpu_aot_destroy(a);
}

/* 5. page edges */
typedef struct { int how; uint64_t faults, rip, addr; uint32_t bytes; } Edge;
static cpu_fault_action on_edge(void *u, cpu_fault *f) {
    Edge *e = u; e->faults++; e->rip = f->guest_rip; e->addr = f->addr; e->bytes = f->bytes;
    if (e->how == 0) return CPU_FAULT_TITLE;
    if (e->how == 1) { mprotect(DATA + PAGE, PAGE, PROT_READ | PROT_WRITE); return CPU_FAULT_RETRY; }
    f->hand = g_alias + (f->addr - (uint64_t)DATA); return CPU_FAULT_BY_HAND;
}
static void edges(void) {
    /* stores of 8, 4 and 2 bytes and half a vector, loads of 8 bytes: first repaired in open memory, then across the edge of a closed page */
    static const struct { const char *n; uint8_t b[6]; uint8_t len, bytes; bool load; } f[] = {
        { "mov [rcx],rdx", { 0x48, 0x89, 0x11, 0xC3 }, 3, 8, false }, { "mov [rcx],edx", { 0x89, 0x11, 0xC3 }, 2, 4, false }, { "mov [rcx],dx", { 0x66, 0x89, 0x11, 0xC3 }, 3, 2, false },
        { "vmovups [rcx],xmm1", { 0xC5, 0xF8, 0x11, 0x09, 0xC3 }, 4, 16, false }, { "mov rax,[rcx]", { 0x48, 0x8B, 0x01, 0xC3 }, 3, 8, true },
    };
    Edge e; cpu_aot *a = mk(SOFT); cpu_aot_set_fault_cb(a, on_edge, &e); uint8_t *code = ARENA + 0xD0000;
    for (int i = 0; i < 5; i++) memcpy(code + 16 * i, f[i].b, 6);
    cpu_aot_add_code(a, (uint64_t)code, 128, 0, NULL, 0); cpu_ctx *c = cpu_ctx_create(a); uint64_t *g = cpu_ctx_gpr(c); unsigned n = 0;
    for (int i = 0; i < 5; i++) {
        for (unsigned o = 0; o < 32; o++) { g[CPU_RCX] = (uint64_t)DATA + (3u << 20) + o; g[CPU_RSP] = STK(0); CK(cpu_call(c, (uint64_t)code + 16 * (unsigned)i, NULL) == CPU_OK, "warm"); }
        for (int how = 0; how < 3; how++) for (unsigned k = 1; k < f[i].bytes; k++) {
            uint8_t *at = DATA + PAGE - k, *al = g_alias + PAGE - k, old[16], want[16]; const uint64_t v = rnd(); cpu_ymm y = { .u64 = { rnd(), rnd(), 0, 0 } };
            mprotect(DATA, 2 * PAGE, PROT_READ | PROT_WRITE); for (unsigned b = 0; b < 16; b++) old[b] = at[b] = al[b] = (uint8_t)rnd();
            memcpy(want, old, 16); if (!f[i].load) memcpy(want, f[i].bytes == 16 ? (void *)&y : (void *)&v, f[i].bytes);
            e = (Edge){ .how = how }; mprotect(DATA + PAGE, PAGE, PROT_NONE); cpu_ctx_set_ymm(c, 1, &y);
            g[CPU_RCX] = (uint64_t)at; g[CPU_RDX] = v; g[CPU_RAX] = 1; g[CPU_RSP] = STK(0); cpu_error er; const cpu_status st = cpu_call(c, (uint64_t)code + 16 * (unsigned)i, &er);
            mprotect(DATA, 2 * PAGE, PROT_READ | PROT_WRITE);
            const unsigned part = !g_hw && f[i].bytes == 16 && k >= 8 ? 8 : 0;    /* a vector goes in two halves: the first may be written */
            if (how == 0) CK(st == CPU_ERR_ACCESS && er.rip == (uint64_t)code + 16 * (unsigned)i && !memcmp(at + part, old + part, k - part), "%s, %s, %u bytes before a closed page: status %d, %s", "fast", f[i].n, k, st, memcmp(at + part, old + part, k - part) ? "HALF DONE" : "untouched");
            else {
                const uint8_t *hi = how == 1 ? at : al; bool ok = st == CPU_OK && e.faults >= 1; uint64_t r; memcpy(&r, old, 8);
                /* by hand the whole access goes through the alias: one fault, both parts there */
                if (f[i].load) ok &= g[CPU_RAX] == r;
                else if (how == 1) ok &= !memcmp(at, want, f[i].bytes);
                else ok &= !memcmp(hi + part, want + part, f[i].bytes - part) && (!part || !memcmp(at, want, part));
                CK(ok, "%s, %s, %u bytes before a closed page, %s: status %d, %llu faults", "fast", f[i].n, k, how == 1 ? "opened by the fault" : "by hand", st, (unsigned long long)e.faults);
                if (how == 2) CK(e.faults == (!g_hw && f[i].bytes == 16 && k < 8 ? 2u : 1u) && e.bytes == (!g_hw && f[i].bytes == 16 ? 8u : f[i].bytes), "%s: %llu faults for one access of %u bytes", f[i].n, (unsigned long long)e.faults, e.bytes);
            }
            n++;
        }
        /* a closed page and an access inside one 4 KiB unit that crosses a line: still one fault for the whole access */
        for (unsigned o = 0; o < 64; o++) {
            uint8_t *at = DATA + PAGE + 1024 + o, *al = g_alias + PAGE + 1024 + o; const uint64_t v = rnd(); cpu_ymm y = { .u64 = { rnd(), rnd(), 0, 0 } }; uint64_t r = rnd(); memcpy(al, &r, 8);
            e = (Edge){ .how = 2 }; mprotect(DATA + PAGE, PAGE, PROT_NONE); cpu_ctx_set_ymm(c, 1, &y); g[CPU_RCX] = (uint64_t)at; g[CPU_RDX] = v; g[CPU_RSP] = STK(0);
            const cpu_status st = cpu_call(c, (uint64_t)code + 16 * (unsigned)i, NULL); mprotect(DATA + PAGE, PAGE, PROT_READ | PROT_WRITE);
            CK(st == CPU_OK && (f[i].load ? g[CPU_RAX] == r : !memcmp(al, f[i].bytes == 16 ? (void *)&y : (void *)&v, f[i].bytes)) && e.faults == (!g_hw && f[i].bytes == 16 ? 2u : 1u), "%s, %s by hand at %u: status %d, %llu faults", "fast", f[i].n, o, st, (unsigned long long)e.faults);
            n++;
        }
    }
    printf("page edges, %s: %u cases\n", "fast", n);
    cpu_ctx_destroy(c); cpu_aot_destroy(a);
}

/* ---------- 6. plain code (CPU_TSO_HW): places moved out of line for a protected page, and threads that are refused ---------- */
static void plain_places(void) {
    static const struct { const char *n; uint8_t b[10]; uint8_t len, align; } f[] = {
        { "mov rax,[rcx]", { 0x48, 0x8B, 0x01 }, 3, 1 }, { "mov rcx,[rcx]", { 0x48, 0x8B, 0x09 }, 3, 1 }, { "mov [rcx],edx", { 0x89, 0x11 }, 2, 1 }, { "mov [rcx],dl", { 0x88, 0x11 }, 2, 1 },
        { "mov rax,[rcx+rdi*8]", { 0x48, 0x8B, 0x04, 0xF9 }, 4, 1 }, { "mov [rcx+rdi*8],rdx", { 0x48, 0x89, 0x14, 0xF9 }, 4, 1 }, { "mov [rcx+rdi*2],edx", { 0x89, 0x14, 0x79 }, 3, 1 },
        { "movzx eax,byte [rcx+rdi]", { 0x0F, 0xB6, 0x04, 0x39 }, 4, 1 }, { "mov [rcx+rdi],dl", { 0x88, 0x14, 0x39 }, 3, 1 },
        { "vmovups ymm1,[rcx+rdi*8]", { 0xC5, 0xFC, 0x10, 0x0C, 0xF9 }, 5, 1 }, { "vmovups [rcx+rdi*8],ymm1", { 0xC5, 0xFC, 0x11, 0x0C, 0xF9 }, 5, 1 },
        { "vmovups xmm1,[rcx+rdi]", { 0xC5, 0xF8, 0x10, 0x0C, 0x39 }, 5, 1 }, { "vmovups [rcx+rdi],xmm1", { 0xC5, 0xF8, 0x11, 0x0C, 0x39 }, 5, 1 },
        { "vmovss xmm1,[rcx+rdi*4]", { 0xC5, 0xFA, 0x10, 0x0C, 0xB9 }, 5, 1 }, { "vmovss [rcx+rdi*4],xmm1", { 0xC5, 0xFA, 0x11, 0x0C, 0xB9 }, 5, 1 },
        { "vbroadcastss ymm1,[rcx]", { 0xC4, 0xE2, 0x7D, 0x18, 0x09 }, 5, 1 }, { "vbroadcastsd ymm1,[rcx]", { 0xC4, 0xE2, 0x7D, 0x19, 0x09 }, 5, 1 },
        { "vpbroadcastb xmm1,[rcx]", { 0xC4, 0xE2, 0x79, 0x78, 0x09 }, 5, 1 }, { "vbroadcastf128 ymm1,[rcx]", { 0xC4, 0xE2, 0x7D, 0x1A, 0x09 }, 5, 1 },
        { "vpextrb [rcx],xmm1,3", { 0xC4, 0xE3, 0x79, 0x14, 0x09, 0x03 }, 6, 1 }, { "vpextrw [rcx],xmm1,3", { 0xC4, 0xE3, 0x79, 0x15, 0x09, 0x03 }, 6, 1 },
        { "vmovups ymm1,[rcx+7f0h]", { 0xC5, 0xFC, 0x10, 0x89, 0xF0, 0x07, 0, 0 }, 8, 1 }, { "vmovups [rcx+7f0h],ymm1", { 0xC5, 0xFC, 0x11, 0x89, 0xF0, 0x07, 0, 0 }, 8, 1 },
        { "vmovups [rcx+2ff0h],xmm1", { 0xC5, 0xF8, 0x11, 0x89, 0xF0, 0x2F, 0, 0 }, 8, 1 }, { "mov rax,[rcx+2ff0h]", { 0x48, 0x8B, 0x81, 0xF0, 0x2F, 0, 0 }, 7, 1 },
        { "add [rcx],rdx", { 0x48, 0x01, 0x11 }, 3, 1 }, { "lock add [rcx],rdx", { 0xF0, 0x48, 0x01, 0x11 }, 4, 8 },
    };
    enum { N = sizeof f / sizeof f[0], ROUNDS = 80, CALM = 40 };
    cpu_aot *a = cpu_aot_create(&(cpu_config){ .tso = CPU_TSO_HW, .no_abi = true, .try_scalar = try_scalar }, NULL);
    if (!a) { CK(false, "no translator"); return; }
    cpu_aot_set_fault_cb(a, by_hand, NULL);
    uint8_t *code = ARENA + 0xF0000, *open = DATA + 2 * PAGE; unsigned wrong = 0, late = 0;
    for (int i = 0; i < N; i++) { memcpy(code + 16 * i, f[i].b, 10); code[16 * i + f[i].len] = 0xC3; }
    cpu_aot_add_code(a, (uint64_t)code, 16 * N, 0, NULL, 0);
    cpu_ctx *c = cpu_ctx_create(a); uint64_t *g = cpu_ctx_gpr(c);
    CK(!mprotect(DATA, PAGE, PROT_NONE), "protect");
    for (int i = 0; i < N; i++) for (int r = 0; r < ROUNDS; r++) {
        for (unsigned k = 0; k < PAGE; k += 8) { const uint64_t v = rnd(); memcpy(open + k, &v, 8); memcpy(g_alias + k, &v, 8); }
        const uint64_t o = (64 + rnd() % 900) & ~(uint64_t)(f[i].align - 1), hands = g_hands;
        uint64_t in[16], out[2][16]; cpu_ymm yin[16], yout[2][16]; cpu_status st[2];
        for (int k = 0; k < 16; k++) { in[k] = rnd(); yin[k] = (cpu_ymm){ .u64 = { rnd(), rnd(), rnd(), rnd() } }; }
        in[CPU_RDI] = rnd() % 16; in[CPU_RSP] = STK(0);
        for (int way = 0; way < 2; way++) {
            memcpy(g, in, sizeof in); g[CPU_RCX] = (uint64_t)(way ? DATA : open) + o;
            for (unsigned k = 0; k < 16; k++) cpu_ctx_set_ymm(c, k, &yin[k]);
            st[way] = cpu_call(c, (uint64_t)code + 16 * (unsigned)i, NULL);
            memcpy(out[way], g, sizeof in); for (unsigned k = 0; k < 16; k++) cpu_ctx_get_ymm(c, k, &yout[way][k]);
        }
        if (out[1][CPU_RCX] == (uint64_t)DATA + o) out[1][CPU_RCX] = (uint64_t)open + o;
        const bool ok = !st[0] && !st[1] && !memcmp(out[0], out[1], sizeof in) && !memcmp(yout[0], yout[1], sizeof yin) && !memcmp(open, g_alias, PAGE);
        if (!ok && wrong++ < 8) printf("  wrong: %s, round %d, at %llu\n", f[i].n, r, (unsigned long long)o);
        if (r >= CALM && g_hands != hands && late++ < 8) printf("  still faults: %s, round %d\n", f[i].n, r);
        g_ok++;
    }
    CK(!mprotect(DATA, PAGE, PROT_READ | PROT_WRITE), "unprotect");
    cpu_stats st; cpu_aot_stats(a, &st);
    CK(!wrong, "plain code on a protected page: %u wrong", wrong); CK(!late, "%u accesses still went through the fault server after %d rounds", late, CALM);
    CK(!st.fault_undecoded && !st.scalar_stub_failed && st.scalar_promoted >= N, "undecoded %llu, stubs failed %llu, places moved %llu", (unsigned long long)st.fault_undecoded, (unsigned long long)st.scalar_stub_failed, (unsigned long long)st.scalar_promoted);
    printf("plain code on a protected page: %d forms, %llu places moved out of line, %u wrong, %u late faults\n", N, (unsigned long long)st.scalar_promoted, wrong, late);
    cpu_ctx_destroy(c); cpu_aot_destroy(a);
}
static _Atomic bool g_deny; static int stand_in(int on) { (void)on; return g_deny ? 5 : 0; }
typedef struct { cpu_aot *a; uint64_t fn, *at; cpu_status st; bool made; } Refused;
static void *refused_thread(void *p) {
    Refused *r = p; cpu_ctx *c = cpu_ctx_create(r->a); uint64_t *g = cpu_ctx_gpr(c);
    g[CPU_RCX] = (uint64_t)r->at; g[CPU_RDX] = 77; g[CPU_RSP] = STK(1); r->st = cpu_call(c, r->fn, NULL); cpu_ctx_destroy(c);
    cpu_aot *b = cpu_aot_create(&(cpu_config){ .tso = CPU_TSO_HW }, NULL); r->made = b != NULL; if (b) cpu_aot_destroy(b);
    return NULL;
}
static void refusals(void) {
    for (int ask = 0; ask < 2; ask++) {
        cpu_aot *a = cpu_aot_create(&(cpu_config){ .tso = ask ? CPU_TSO_ELIDED : CPU_TSO_HW, .ask_order = ask }, NULL); CK(a, "granted, but no translator"); if (!a) return;
        uint8_t *code = ARENA + 0xF8000; memcpy(code, "\x48\x89\x11\xC3", 4); cpu_aot_add_code(a, (uint64_t)code, 4, 0, NULL, 0);
        uint64_t *at = (uint64_t *)(void *)(DATA + (2u << 20)); *at = 5; pthread_t t; Refused r = { a, (uint64_t)code, at, CPU_OK, false };
        g_deny = true; pthread_create(&t, NULL, refused_thread, &r); pthread_join(t, NULL);
        CK(r.st == CPU_ERR_ORDER && *at == 5 && !r.made, "a refused thread: status %d, memory %s, translator %s", r.st, *at == 5 ? "untouched" : "WRITTEN", r.made ? "MADE" : "refused");
        g_deny = false; const unsigned n = cpu_order_threads(); pthread_create(&t, NULL, refused_thread, &r); pthread_join(t, NULL);
        CK(r.st == CPU_OK && *at == 77 && r.made && cpu_order_threads() == n + 1, "a granted thread: status %d", r.st);
        cpu_aot_destroy(a);
    }
}

/* The game stores, then calls a function of ours that only loads (with acquire, as a wait looks at an event); or it stores and a LOCK CMPXCHG
 * fails, then it loads. Two threads, each with the other's place: never may both miss the other's store. Returns how often both did. */
static void looks(cpu_ctx *c, void *user) { (void)user; uint64_t *g = cpu_ctx_gpr(c); g[CPU_RAX] = __atomic_load_n((uint64_t *)(uintptr_t)g[CPU_R8], __ATOMIC_ACQUIRE); }
typedef struct { cpu_aot *a; uint64_t fn, call, *own, *other, *res, idle, rounds; int id; } St;
static atomic_int g_st[2];
static void *st_thread(void *p) {
    St *s = p; cpu_ctx *c = cpu_ctx_create(s->a); uint64_t *g = cpu_ctx_gpr(c);
    for (uint64_t r = 0; r < s->rounds; r++) {
        for (int k = 0; k < 64; k++) __atomic_store_n(&s->own[16 * k + 8], r, __ATOMIC_RELAXED);
        g[CPU_RCX] = (uint64_t)s->own; g[CPU_RDX] = r + 1; g[CPU_R8] = (uint64_t)s->other; g[CPU_R9] = s->call; g[CPU_R10] = (uint64_t)&s->idle; g[CPU_RSP] = STK(1 + s->id) - 8;
        atomic_store(&g_st[s->id], (int)(2 * r + 1)); while (atomic_load(&g_st[!s->id]) < (int)(2 * r + 1)) {}
        if (cpu_call(c, s->fn, NULL) != CPU_OK) abort();
        s->res[r] = g[CPU_RAX];
        atomic_store(&g_st[s->id], (int)(2 * r + 2)); while (atomic_load(&g_st[!s->id]) < (int)(2 * r + 2)) {}
    }
    cpu_ctx_destroy(c); return NULL;
}
static uint64_t store_then(cpu_tso_mode tso, bool call, uint64_t rounds) {
    cpu_aot *a = cpu_aot_create(&(cpu_config){ .tso = tso, .tso_rcpc = true, .tso_split_vec = true }, NULL); if (!a) { CK(false, "no translator"); return 0; }
    /* mov [rcx],rdx; jmp r9 (into the thunk)  |  mov [rcx],rdx; mov eax,1; lock cmpxchg [r10],rdx (holds 0: fails); mov rax,[r8]; ret */
    static const char viacall[] = "\x48\x89\x11\x41\xFF\xE1", viacas[] = "\x48\x89\x11\xB8\x01\x00\x00\x00\xF0\x49\x0F\xB1\x12\x49\x8B\x00\xC3";
    uint8_t *code = ARENA + 0xFA000; memcpy(code, viacall, sizeof viacall - 1); memcpy(code + 64, viacas, sizeof viacas - 1);
    cpu_aot_add_code(a, (uint64_t)code, 128, 0, NULL, 0); const uint64_t th = (uint64_t)ARENA + 0xFB000; CK(cpu_aot_add_thunk2(a, th, looks, NULL) == CPU_OK, "thunk");
    uint64_t *x = (uint64_t *)(void *)(DATA + (7u << 20)), *y = x + 4096, *r0 = calloc(rounds, 8), *r1 = calloc(rounds, 8), both_old = 0; memset(x, 0, 65536);
    St s[2] = { { a, (uint64_t)code + (call ? 0 : 64), th, x, y, r0, 0, rounds, 0 }, { a, (uint64_t)code + (call ? 0 : 64), th, y, x, r1, 0, rounds, 1 } };
    pthread_t t[2]; pthread_attr_t at; qos(&at); atomic_store(&g_st[0], 0); atomic_store(&g_st[1], 0);
    for (int i = 0; i < 2; i++) pthread_create(&t[i], &at, st_thread, &s[i]);
    for (int i = 0; i < 2; i++) pthread_join(t[i], NULL);
    for (uint64_t r = 0; r < rounds; r++) both_old += r0[r] <= r && r1[r] <= r;
    printf("store, then %s, tso %d: neither saw the other's store in %llu of %llu\n", call ? "a called function looks" : "a LOCK CMPXCHG that fails and a load", tso, (unsigned long long)both_old, (unsigned long long)rounds);
    free(r0); free(r1); cpu_aot_destroy(a); return both_old;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (mmap(ARENA, ARENA_SZ, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) != ARENA) { perror("arena"); return 2; }
    g_alias = aligned_alloc(PAGE, 2 * PAGE); g_first = calloc(L, 8); g_second = calloc(L, 8);
    g_hw = argc > 1 && !strcmp(argv[1], "--hw");
    if (g_hw) {
        if (!cpu_order_available()) { printf("the system refuses this process the processor's x86 order\n"); return 3; }
        values(CPU_TSO_HW); plain_places(); edges(); tearing();
        uint64_t bad = 0;
        for (int i = 0; i < 3; i++) bad += order(false, false, 1500, true) + order(false, true, 1500, true) + order(true, false, 700, true) + order(true, true, 700, true);
        CK(!locked(true, false, 1500), "lock xadd is no full barrier"); CK(!locked(true, true, 1500), "a promoted lock xadd is no full barrier");
        CK(!store_then(CPU_TSO_HW, true, 300000), "a store came after what a called function loaded"); CK(!store_then(CPU_TSO_HW, false, 300000), "a failed LOCK CMPXCHG is no full barrier");
        printf("cpu_repair, the processor's order: %llu wrong orders; %d ok, %d fail\n", (unsigned long long)bad, g_ok, g_fail); return g_fail != 0;
    }
    values(CPU_TSO_ELIDED); values(CPU_TSO_STRICT);
    cpu_order_test(stand_in); refusals(); g_hw = true;
    values(CPU_TSO_HW); plain_places(); edges(); tearing();
    uint64_t seen_wrong = 0; for (int i = 0; i < 12 && !seen_wrong; i++) seen_wrong += order(false, false, 1500, false);
    CK(seen_wrong, "the check itself: plain code without the processor's order has to show wrong orders");
    CK(!store_then(CPU_TSO_HW, true, 300000), "a store came after what a called function loaded"); CK(!store_then(CPU_TSO_HW, false, 300000), "a failed LOCK CMPXCHG is no full barrier");
    printf("without any order, for comparison (may show some or none): "); (void)store_then(CPU_TSO_NONE, true, 300000);
    g_hw = false; cpu_order_test(NULL);
    edges(); tearing();
    order(false, false, 1500, true); order(false, true, 700, true); order(true, false, 700, true);
    CK(!locked(true, false, 1500), "lock xadd is no full barrier"); CK(!locked(true, true, 1500), "a promoted lock xadd is no full barrier");
    uint64_t sb = 0; for (int i = 0; i < 10 && !sb; i++) sb += locked(false, false, 500);
    CK(sb, "the check itself: a plain store and load without order have to show it");
    printf("cpu_repair %s: %d ok, %d fail\n", "fast", g_ok, g_fail);
    return g_fail != 0;
}
