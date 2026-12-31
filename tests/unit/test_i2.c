/* The translator from x86 to ARM (src/cpu): test_i2 [--signal] [group...]; --neg plants faults, --crash N are the child modes it uses. */
#define _DARWIN_C_SOURCE
#include "cpu_aot.h"
#include "os_pe.h"
#include <string.h>
#include "i2_blobs.h"
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static _Atomic int n_ok, n_fail;
static const char *group = "";
static cpu_fault_mode fmode = CPU_FAULT_MACH;
static void ck(bool ok, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void ck(bool ok, const char *fmt, ...) {
    if (ok) { n_ok++; return; }
    if (n_fail++ < 40) { char b[512]; va_list ap; va_start(ap, fmt); vsnprintf(b, sizeof b, fmt, ap); va_end(ap); printf("FAIL [%s] %s\n", group, b); }
}
static double now(void) { return (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) * 1e-9; }
static uint64_t rnd_s(uint64_t *s) { *s ^= *s << 13; *s ^= *s >> 7; *s ^= *s << 17; return *s * 0x2545F4914F6CDD1Dull; }
static uint64_t seed = 0x9E3779B97F4A7C15ull;
static uint64_t rnd(void) { return rnd_s(&seed); }

#define ARENA ((uint8_t *)0x9000000000ull)
enum { ARENA_SZ = 256 << 20 };
#define STK(t) (0x9000000000ull + ARENA_SZ - 65536ull * (unsigned)(2 + 4 * (t)))
#define DATA ((uint8_t *)0x9008000000ull)
static void arena_init(void) {
    if (mmap(ARENA, ARENA_SZ, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) != ARENA) { perror("arena"); exit(2); }
}
static cpu_aot *mk(cpu_config cf) {
    cpu_error e;
    cf.fault_mode = fmode;
    if (!cf.cache_size) cf.cache_size = 8 << 20;
    cpu_aot *a = cpu_aot_create(&cf, &e);
    if (!a) { printf("create: %s\n", e.msg); exit(2); }
    return a;
}
static cpu_ctx *mkc(cpu_aot *a, int t) { cpu_ctx *c = cpu_ctx_create(a); if (!c) exit(2); cpu_ctx_gpr(c)[CPU_RSP] = STK(t); return c; }

/* thunks and ranges without capacity walls */
static void th_idx(cpu_ctx *c, void *u) { uint64_t *g = cpu_ctx_gpr(c); g[CPU_RAX] = (uint64_t)(uintptr_t)u * 3 + g[CPU_RDX]; }
static const uint8_t call_rcx[] = { 0x48, 0x83, 0xEC, 40, 0xFF, 0xD1, 0x48, 0x83, 0xC4, 40, 0xC3 };
static void t_thunks(void) {
    group = "thunks";
    enum { N = 20000 };
    memcpy(ARENA, call_rcx, sizeof call_rcx);
    cpu_aot *a = mk((cpu_config){ .slab_size = 262144 }); /* 20,000 thunks span many slabs */
    cpu_aot_add_code(a, (uint64_t)ARENA, 64, 0, NULL, 0);
    for (uint64_t i = 0; i < N; i++) ck(cpu_aot_add_thunk2(a, OS_MEM_HI + 16 * i, th_idx, (void *)(uintptr_t)(i + 1)) == CPU_OK, "thunk %llu", (unsigned long long)i);
    cpu_ctx *c = mkc(a, 0); uint64_t *g = cpu_ctx_gpr(c);
    for (uint64_t i = 0; i < N; i++) {
        g[CPU_RCX] = OS_MEM_HI + 16 * i; g[CPU_RDX] = i ^ 0x55; g[CPU_RSP] = STK(0);
        ck(cpu_call(c, (uint64_t)ARENA, NULL) == CPU_OK && g[CPU_RAX] == (i + 1) * 3 + (i ^ 0x55), "call thunk %llu", (unsigned long long)i);
    }
    printf("  %d thunks registered and called\n", N);
    cpu_ctx_destroy(c); cpu_aot_destroy(a);
    /* 1,000 code ranges and 1,000 disjoint RO ranges: each function loads from its own one */
    enum { R = 1000 };
    a = mk((cpu_config){ .tso = CPU_TSO_ELIDED });
    uint32_t order[R]; for (uint32_t i = 0; i < R; i++) order[i] = i;
    for (uint32_t i = R - 1; i; i--) { uint32_t j = (uint32_t)(rnd() % i), t = order[i]; order[i] = order[j]; order[j] = t; }
    for (uint32_t k = 0; k < R; k++) {
        uint32_t i = order[k];
        uint8_t *f = ARENA + 4096 + i * 64, *ro = DATA + i * 64;
        uint64_t v = i * 0x1111111111ull; memcpy(ro, &v, 8); memcpy(ro + 32, &v, 8);
        /* mov rax,[rip+ro]; add rax,[rip+ro+32 (not read-only)]; ret */
        uint8_t code[15] = { 0x48, 0x8B, 0x05, 0, 0, 0, 0, 0x48, 0x03, 0x05, 0, 0, 0, 0, 0xC3 };
        int32_t d1 = (int32_t)(ro - (f + 7)), d2 = (int32_t)(ro + 32 - (f + 14)); memcpy(code + 3, &d1, 4); memcpy(code + 10, &d2, 4); memcpy(f, code, 15);
        ck(cpu_aot_add_code(a, (uint64_t)f, 15, 0, NULL, 0) == CPU_OK && cpu_aot_add_rodata(a, (uint64_t)ro, 8) == CPU_OK, "range %u", i);
    }
    c = mkc(a, 0); g = cpu_ctx_gpr(c);
    for (uint32_t i = 0; i < R; i++) { g[CPU_RSP] = STK(0); ck(cpu_call(c, (uint64_t)ARENA + 4096 + i * 64, NULL) == CPU_OK && g[CPU_RAX] == 2 * (i * 0x1111111111ull), "range fn %u", i); }
    cpu_stats st; cpu_aot_stats(a, &st);
    ck(st.mem_total == 3 * R && st.mem_elided == 2 * R /* RO load + RET */, "exactly the RO loads are unordered (%llu of %llu)", (unsigned long long)st.mem_elided, (unsigned long long)st.mem_total);
    ck(cpu_call(c, (uint64_t)ARENA + 4096 + 15, NULL) == CPU_ERR_BAD_RIP, "gap between ranges is not code");
    printf("  %d code ranges, %d RO ranges: %llu of %llu accesses unordered (the RO loads and the RETs)\n", R, R, (unsigned long long)st.mem_elided, (unsigned long long)st.mem_total);
    cpu_ctx_destroy(c); cpu_aot_destroy(a);
}

/* slabs and veneers */
/* f_i: sub rsp,8; { lea rax,[rax+rcx+imm] } * pad; call f_next; add rsp,8; ret      (last: no call) */
enum { FN = 2048 };
static uint8_t *emit_fn(uint32_t i, uint32_t pad, int32_t next, bool jmp) {
    uint8_t *f = ARENA + i * FN, *p = f;
    if (!jmp) { memcpy(p, "\x48\x83\xEC\x08", 4); p += 4; }
    for (uint32_t k = 0; k < pad; k++) { memcpy(p, "\x48\x8D\x84\x08", 4); int32_t v = (int32_t)(i * 7 + k); memcpy(p + 4, &v, 4); p += 8; }
    if (next >= 0) { int32_t rel = (int32_t)((ARENA + (uint32_t)next * FN) - (p + 5)); *p++ = jmp ? 0xE9 : 0xE8; memcpy(p, &rel, 4); p += 4; }
    if (!jmp) { memcpy(p, "\x48\x83\xC4\x08", 4); p += 4; *p++ = 0xC3; } else if (next < 0) *p++ = 0xC3;
    return f;
}
static uint64_t sum_fn(uint32_t i, uint32_t pad) { uint64_t s = 0; for (uint32_t k = 0; k < pad; k++) s += i * 7 + k; return s; }
static void *chain_thread(void *p) {
    cpu_aot *a = ((void **)p)[0]; uint64_t want = *(uint64_t *)((void **)p)[1]; int t = (int)(intptr_t)((void **)p)[2];
    cpu_ctx *c = mkc(a, t); uint64_t *g = cpu_ctx_gpr(c);
    for (int r = 0; r < 200; r++) { g[CPU_RAX] = g[CPU_RCX] = 0; g[CPU_RSP] = STK(t); ck(cpu_call(c, (uint64_t)ARENA, NULL) == CPU_OK && g[CPU_RAX] == want, "chain result, thread %d", t); }
    cpu_ctx_destroy(c); return NULL;
}
static void t_slabs(void) {
    group = "slabs";
    enum { N = 400, PAD = 200 };
    for (int cfg = 0; cfg < 6; cfg++) {
        bool jmp = cfg & 1, eager = cfg < 4, threads = cfg >= 4;
        /* visit order strided so that consecutive functions live in different slabs */
        uint64_t want = 0;
        static uint32_t seq[N]; for (uint32_t i = 0; i < N; i++) seq[i] = i * 171 % N;
        for (uint32_t i = 0; i < N; i++) { emit_fn(seq[i], PAD, i + 1 < N ? (int32_t)seq[i + 1] : -1, jmp); want += sum_fn(seq[i], PAD); }
        cpu_aot *a = mk((cpu_config){ .cache_size = 64 << 20, .slab_size = 131072, .tso = cfg & 2 ? CPU_TSO_ELIDED : CPU_TSO_NONE });
        for (uint32_t i = 0; i < N; i++) cpu_aot_add_code(a, (uint64_t)ARENA + i * FN, FN, 0, NULL, 0);
        {   /* compiled in index order, called in strided order: consecutive functions sit in different slabs */
            for (uint32_t i = 0; i < N; i++) ck(cpu_aot_compile(a, (uint64_t)ARENA + i * FN, NULL) == CPU_OK, "compile %u", i);
            if (eager) cpu_aot_link(a);
        }
        cpu_stats st;
        if (threads) { /* four threads link lazily through the same sites at once */
            pthread_t th[4]; void *arg[4][3];
            for (int i = 0; i < 4; i++) { arg[i][0] = a; arg[i][1] = &want; arg[i][2] = (void *)(intptr_t)i; pthread_create(&th[i], NULL, chain_thread, arg[i]); }
            for (int i = 0; i < 4; i++) pthread_join(th[i], NULL);
        } else {
            cpu_ctx *c = mkc(a, 0); uint64_t *g = cpu_ctx_gpr(c);
            cpu_aot_stats(a, &st);
            uint64_t ch0 = st.chained;
            for (int r = 0; r < 3; r++) { /* the first run's return to the host is the only legitimate dispatch */ g[CPU_RAX] = g[CPU_RCX] = 0; g[CPU_RSP] = STK(0); ck(cpu_call(c, (uint64_t)ARENA, NULL) == CPU_OK && g[CPU_RAX] == want, "cross-slab %s chain", jmp ? "JMP" : "CALL"); }
            cpu_aot_stats(a, &st);
            ck(st.chained == ch0 && st.dispatches == 1, "fully linked: no runtime exits (%llu dispatches)", (unsigned long long)st.dispatches);
            cpu_ctx_destroy(c);
        }
        cpu_aot_stats(a, &st);
        ck(st.slabs >= 8 && st.veneers > 0 && st.cross_slab > N / 2 && !st.veneer_full, "slabs %llu veneers %llu cross %llu", (unsigned long long)st.slabs, (unsigned long long)st.veneers, (unsigned long long)st.cross_slab);
        printf("  %s chain of %d functions, %s: %llu slabs, %llu veneers, %llu cross-slab links\n", jmp ? "JMP" : "CALL", N, threads ? "4 threads linking lazily" : "linked ahead", (unsigned long long)st.slabs, (unsigned long long)st.veneers, (unsigned long long)st.cross_slab);
        cpu_aot_destroy(a);
    }
}

/* faults */
#define GUARD ((uint8_t *)0xB000000000ull)      /* never accessible: TITLE */
#define HAND ((uint8_t *)0xB100000000ull)       /* never accessible, served from an alias: BY_HAND */
#define LAZY ((uint8_t *)0xB200000000ull)       /* accessible after the callback has run: RETRY (one 16 KiB page per thread) */
enum { GSZ = 1 << 20, NT = 4 };
static uint8_t *hand_alias;
typedef struct { cpu_ctx *c; int t; uint64_t want_rip, want_addr; uint32_t bytes, acc; bool rmw, quiet; _Atomic uint64_t seen, wrong; uint64_t r15; } tstate;
static tstate ts[NT];
static _Atomic uint64_t cb_calls, cb_foreign, hands, hands_done, hands_wrong;
static _Thread_local uint64_t in_hand; /* like mem's hand table: opened by the callback, closed by the same thread */
static void hand_done(void *u, cpu_fault *f) { (void)u; hands_done++; if (in_hand != f->addr + f->bytes) hands_wrong++; in_hand = 0; }
static uint64_t stub_page;
static uint64_t fpcr(void) { uint64_t v; __asm__ volatile("mrs %0, fpcr" : "=r"(v)); return v; }
static cpu_fault_action fault_cb(void *user, cpu_fault *f) {
    (void)user;
    cb_calls++;
    tstate *t = NULL;
    for (int i = 0; i < NT; i++) if (ts[i].c == f->ctx) t = &ts[i];
    if (!t) { cb_foreign++; return CPU_FAULT_NOT_OURS; }
    bool ok = f->guest_rip == t->want_rip && f->addr == t->want_addr && f->can_raise;
    if (f->in_jit) ok = ok && f->bytes == t->bytes && (f->access == t->acc || (t->rmw && f->access == CPU_ACCESS_W)) && f->gpr[CPU_R15] == t->r15 && f->gpr[CPU_RSP] != 0;
    uint64_t back = 0;
    if (f->in_jit) ok = ok && cpu_aot_host_to_guest_rip(f->aot, (const void *)(uintptr_t)f->host_pc, &back) && back == f->guest_rip;
    t->seen++;
    if (!ok) { if (!t->wrong++ && !t->quiet) printf("  thread %d: rip %llx want %llx addr %llx want %llx bytes %u/%u acc %u/%u r15 %llx/%llx\n", t->t, (unsigned long long)f->guest_rip, (unsigned long long)t->want_rip, (unsigned long long)f->addr, (unsigned long long)t->want_addr, f->bytes, t->bytes, f->access, t->acc, (unsigned long long)f->gpr[CPU_R15], (unsigned long long)t->r15); }
    uint64_t a = f->addr;
    if (stub_page && f->fault_addr >= stub_page && f->fault_addr < stub_page + 16384) { mprotect((void *)stub_page, 16384, PROT_READ | PROT_WRITE); return CPU_FAULT_RETRY; } /* the access starts on the page before */
    if (a >= (uint64_t)GUARD && a < (uint64_t)GUARD + GSZ) return CPU_FAULT_TITLE;
    if (a >= (uint64_t)HAND && a < (uint64_t)HAND + GSZ) { f->hand = hand_alias + (a - (uint64_t)HAND); f->done = hand_done; if (in_hand) hands_wrong++; in_hand = a + f->bytes; hands++; return CPU_FAULT_BY_HAND; }
    if (a >= (uint64_t)LAZY && a < (uint64_t)LAZY + GSZ) { mprotect((void *)(a & ~16383ull), 16384, PROT_READ | PROT_WRITE); return CPU_FAULT_RETRY; }
    return CPU_FAULT_NOT_OURS;
}
enum { NFORM = sizeof forms / sizeof forms[0], NK = 12, SLOT = 96 };
#define SLOT_RIP(f, k) ((uint64_t)ARENA + ((uint64_t)(f) * NK + (uint64_t)(k)) * SLOT)
#define LEN_K(k) ((unsigned)(k) * 3)
static const uint64_t CROSS = 0x9000000000ull + 1048576; /* cross_k slots */
enum { NX = 64 };
static void build_slots(void) {
    for (int f = 0; f < NFORM; f++) for (int k = 0; k < NK; k++) {
        uint8_t *p = (uint8_t *)SLOT_RIP(f, k); memset(p, 0xCC, SLOT);
        for (int i = 0; i < k; i++) memcpy(p + 3 * i, "\x49\xFF\xC7", 3);          /* inc r15 */
        memcpy(p + 3 * k, forms[f].b, forms[f].n); p[3 * k + forms[f].n] = 0xC3;
        memcpy(p + 64, "\xB8\x34\x12\x00\x00\x4C\x01\xF8\xC3", 9);                 /* handler: mov eax,0x1234; add rax,r15; ret */
    }
    for (int i = 0; i < NX; i++) { /* mov rax,[rcx+13]; mov [rcx+29],rdx; mov r10d,[rcx+30+16i]... all cross 16 bytes */
        uint8_t *p = (uint8_t *)CROSS + i * 64;
        memcpy(p, "\x48\x8B\x41\x0D\x48\x89\x51\x2D\x44\x8B\x51\x1E\x4C\x01\xD0\xC3", 16);
    }
}
static uint64_t ea_of(int f, uint64_t rcx, uint64_t r8) { return forms[f].off == 16 ? rcx + 16 + 8 * r8 : forms[f].off == -64 ? rcx - 64 + 4 * r8 : rcx + (uint64_t)forms[f].off * r8; }
static void set_state(tstate *t, uint64_t *s, uint64_t rcx) {
    uint64_t *g = cpu_ctx_gpr(t->c);
    for (int i = 0; i < 16; i++) g[i] = rnd_s(s);
    g[CPU_RSP] = STK(t->t); g[CPU_RCX] = rcx; g[CPU_R8] = 2;
    for (unsigned i = 0; i < 16; i++) { cpu_ymm y; for (int k = 0; k < 4; k++) y.u64[k] = rnd_s(s); cpu_ctx_set_ymm(t->c, i, &y); }
    cpu_ctx_set_flags(t->c, 0);
}
static cpu_aot *fa;
static _Atomic bool churn_stop;
static void *fault_thread(void *p) {
    tstate *t = p; uint64_t s = 0x1234567 + (uint64_t)t->t * 0x9E3779B97F4A7C15ull;
    uint64_t *g = cpu_ctx_gpr(t->c); cpu_error e;
    for (int it = 0; it < 6000; it++) {
        int f = (int)(rnd_s(&s) % NFORM), k = (int)(rnd_s(&s) % NK);
        int kind = (int)(rnd_s(&s) % 4);
        uint64_t rip = SLOT_RIP(f, k), save[16];
        bool flow = f >= NFORM - 2, push = f == NFORM - 3;
        if (kind == 0) { /* guest exception: exact RIP, exact state, resumable */
            uint64_t rcx = (uint64_t)GUARD + 4096 + (rnd_s(&s) % (GSZ - 8192) & ~15ull);
            set_state(t, &s, rcx); memcpy(save, g, sizeof save);
            t->want_rip = rip + LEN_K(k); t->want_addr = ea_of(f, rcx, 2); t->bytes = forms[f].bytes; t->acc = forms[f].acc; t->r15 = save[CPU_R15] + (uint64_t)k;
            cpu_status st = cpu_call(t->c, rip, &e);
            ck(st == CPU_ERR_ACCESS && e.rip == t->want_rip && e.aux >= t->want_addr && e.aux < t->want_addr + forms[f].bytes, "%s k=%d: %s rip %llx want %llx", forms[f].name, k, cpu_status_name(st), (unsigned long long)e.rip, (unsigned long long)t->want_rip);
            ck(e.nbytes == forms[f].n && !memcmp(e.bytes, forms[f].b, forms[f].n), "%s: bytes", forms[f].name);
            bool same = g[CPU_R15] == t->r15 && g[CPU_RSP] == save[CPU_RSP] - 8;
            for (int i = 0; i < 15; i++) if (i != CPU_RSP) same = same && g[i] == save[i];
            ck(same, "%s: every GPR is architectural at the fault", forms[f].name);
            ck(!cpu_resume(t->c, rip + 64, &e) && g[CPU_RAX] == 0x1234 + t->r15 && g[CPU_RSP] == save[CPU_RSP], "%s: resume in a handler", forms[f].name);
        } else if (kind == 1 && !flow && !push) { /* by hand == same instruction on ordinary memory */
            uint64_t off = 4096 * (uint64_t)(t->t + 1) + (rnd_s(&s) % 2048 & ~31ull), s2 = s;
            uint8_t *nat = DATA + 65536 * (uint64_t)(t->t + 1) + off, *al = hand_alias + off;
            for (int i = -128; i < 128; i++) nat[i] = al[i] = (uint8_t)rnd_s(&s2);
            uint64_t s3 = s2, s4 = s2, r1[16], r2[16]; cpu_ymm y1[16], y2[16];
            set_state(t, &s3, (uint64_t)nat); ck(!cpu_call(t->c, rip, &e), "native %s", e.msg); memcpy(r1, g, sizeof r1); for (unsigned i = 0; i < 16; i++) cpu_ctx_get_ymm(t->c, i, &y1[i]);
            set_state(t, &s4, (uint64_t)HAND + off); t->want_rip = rip + LEN_K(k); t->want_addr = ea_of(f, (uint64_t)HAND + off, 2); t->bytes = forms[f].bytes; t->acc = forms[f].acc; t->r15 = g[CPU_R15] + (uint64_t)k;
            uint64_t seen = t->seen;
            t->rmw = !strcmp(forms[f].name, "add m,r"); /* RMW without LOCK faults twice: load, then store */
            cpu_status st = cpu_call(t->c, rip, &e); memcpy(r2, g, sizeof r2); for (unsigned i = 0; i < 16; i++) cpu_ctx_get_ymm(t->c, i, &y2[i]);
            t->rmw = false;
            r1[CPU_RCX] = r2[CPU_RCX] = 0;
            ck(!st && t->seen > seen && !memcmp(r1, r2, sizeof r1) && !memcmp(y1, y2, sizeof y1) && !memcmp(nat - 128, al - 128, 256), "%s: by hand equals direct (%s)", forms[f].name, e.msg);
            s = s2;
        } else if (kind == 2 && !flow && !push) { /* fix up and retry */
            uint8_t *pg = LAZY + 16384 * (uint64_t)(2 * t->t + 1); uint64_t rcx = (uint64_t)pg + 4096 + (rnd_s(&s) % 4096 & ~15ull);
            mprotect(pg, 16384, PROT_NONE);
            set_state(t, &s, rcx); t->want_rip = rip + LEN_K(k); t->want_addr = ea_of(f, rcx, 2); t->bytes = forms[f].bytes; t->acc = forms[f].acc; t->r15 = g[CPU_R15] + (uint64_t)k;
            uint64_t seen = t->seen;
            ck(!cpu_call(t->c, rip, &e) && t->seen == seen + 1, "%s: retried exactly once (%s)", forms[f].name, e.msg);
        } else { /* 16-byte-crossing accesses, same sites for all threads */
            uint8_t *b = DATA + (4 << 20) + 4096 * t->t; uint64_t v = rnd_s(&s), d = rnd_s(&s), o; uint32_t v2 = (uint32_t)rnd_s(&s);
            memset(b, 0, 128); memcpy(b + 13, &v, 8); memcpy(b + 30, &v2, 4);
            g[CPU_RCX] = (uint64_t)b; g[CPU_RDX] = d; g[CPU_RSP] = STK(t->t);
            memcpy(b + 13, &v, 8);
            ck(!cpu_call(t->c, CROSS + (rnd_s(&s) % NX) * 64, &e), "cross: %s", e.msg); memcpy(&o, b + 45, 8);
            ck(g[CPU_RAX] == v + v2 && o == d, "crossing accesses: %llx want %llx, stored %llx want %llx", (unsigned long long)g[CPU_RAX], (unsigned long long)(v + v2), (unsigned long long)o, (unsigned long long)d);
        }
    }
    return NULL;
}
static void *churn(void *p) { /* keeps the compiler and its lock busy during all of this */
    (void)p;
    for (uint32_t i = 0; !churn_stop; i = (i + 1) % 1000) { cpu_aot_compile(fa, (uint64_t)ARENA + (64 << 20) + i * 64, NULL); if (!(i % 100)) { cpu_stats s; cpu_aot_stats(fa, &s); usleep(50); } }
    return NULL;
}
static void th_touch(cpu_ctx *c, void *user) { (void)user; uint64_t *g = cpu_ctx_gpr(c); g[CPU_RAX] = *(volatile uint64_t *)(uintptr_t)g[CPU_RDX]; }
static void t_faults(void) {
    group = "faults";
    build_slots();
    for (int i = 0; i < 1000; i++) memcpy(ARENA + (64 << 20) + i * 64, "\x48\x89\xC8\x48\x83\xC0\x07\xC3", 8);
    static const uint8_t *const R[3] = { GUARD, HAND, LAZY };
    for (int i = 0; i < 3; i++) if (mmap((void *)(uintptr_t)R[i], GSZ, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) != (void *)(uintptr_t)R[i]) exit(2);
    hand_alias = mmap(NULL, GSZ, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    uint64_t patches = 0, faults = 0, fpcr0 = fpcr();
    for (int cfg = 0; cfg < 4; cfg++) {
        fa = mk((cpu_config){ .cache_size = 32 << 20, .slab_size = 1 << 20, .tso = cfg == 0 ? CPU_TSO_NONE : cfg == 2 ? CPU_TSO_STRICT : CPU_TSO_ELIDED, .tso_rcpc = cfg == 3 });
        cpu_aot_add_code(fa, (uint64_t)ARENA, 1 << 20, 0, NULL, 0); cpu_aot_add_code(fa, CROSS, 1 << 20, 0, NULL, 0); cpu_aot_add_code(fa, (uint64_t)ARENA + (64 << 20), 1 << 20, 0, NULL, 0);
        cpu_aot_set_fault_cb(fa, fault_cb, NULL);
        pthread_t th[NT], ch;
        churn_stop = false;
        for (int i = 0; i < NT; i++) { memset(&ts[i], 0, sizeof ts[i]); ts[i].t = i; ts[i].c = mkc(fa, i); }
        pthread_create(&ch, NULL, churn, NULL);
        double t0 = now();
        for (int i = 0; i < NT; i++) pthread_create(&th[i], NULL, fault_thread, &ts[i]);
        for (int i = 0; i < NT; i++) pthread_join(th[i], NULL);
        double dt = now() - t0;
        churn_stop = true; pthread_join(ch, NULL);
        cpu_stats st; cpu_aot_stats(fa, &st);
        uint64_t n = 0, w = 0; for (int i = 0; i < NT; i++) { n += ts[i].seen; w += ts[i].wrong; }
        ck(!w && n > 10000, "callback saw exact RIP/address/size/registers: %llu faults, %llu wrong", (unsigned long long)n, (unsigned long long)w);
        ck(cfg == 0 ? st.align_patches == 0 : st.align_patches == 3 * NX, "each crossing site patched exactly once: %llu", (unsigned long long)st.align_patches);
        patches += st.align_patches; faults += n;
        printf("  cfg %d: 4 threads, %llu callback faults, %llu mismatches, %llu sites backpatched, %.2f s\n", cfg, (unsigned long long)n, (unsigned long long)w, (unsigned long long)st.align_patches, dt);
        /* single-threaded: helpers, thunks, callbacks */
        tstate *t = &ts[0]; uint64_t *g = cpu_ctx_gpr(t->c), save[16]; cpu_error e; uint64_t s = 99;
        memcpy(ARENA + 900000, "\x48\x83\xEC\x28\xE8\x17\x00\x00\x00\x48\x83\xC4\x28\xC3", 14); /* sub rsp,40; call +23 (thunk at +32); add; ret */
        { /* inside an embedder callback: cannot raise, retry works */
            cpu_aot *b = mk((cpu_config){ 0 }); cpu_aot_add_code(b, (uint64_t)ARENA, 1 << 20, 0, NULL, 0); cpu_aot_set_fault_cb(b, fault_cb, NULL);
            cpu_aot_add_thunk2(b, (uint64_t)ARENA + 900032, th_touch, NULL);
            cpu_ctx *old = t->c; t->c = cpu_ctx_create(b); g = cpu_ctx_gpr(t->c);
            mprotect(LAZY, 16384, PROT_NONE); t->quiet = true; g[CPU_RSP] = STK(0); g[CPU_RDX] = (uint64_t)LAZY + 8; uint64_t w0 = t->wrong, seen = t->seen;
            ck(!cpu_call(t->c, (uint64_t)ARENA + 900000, &e) && t->seen == seen + 1 && t->wrong == w0 + 1 /* can_raise is false there */, "retry inside a host callback");
            t->wrong = w0; cpu_ctx_destroy(t->c); cpu_aot_destroy(b); t->c = old;
        }
        if (cfg) { /* a backpatched access that then faults: the PC is in the split stub, the RIP must still be the original instruction's */
            g = cpu_ctx_gpr(t->c);
            for (int i = 0; i < NX; i++) {
                uint64_t r = CROSS + (uint64_t)i * 64;
                for (int k = 0; k < 3; k++) { /* load, store, load32 of the same function, each on an inaccessible page with the others reachable */
                    static const int off[3] = { 13, 45, 30 }, len[3] = { 0, 4, 8 }, by[3] = { 8, 8, 4 };
                    g[CPU_RCX] = (uint64_t)GUARD + 16384; g[CPU_RDX] = 1; g[CPU_RSP] = STK(0); g[CPU_R15] = t->r15 = 5;
                    t->want_rip = r + (uint64_t)len[k]; t->want_addr = (uint64_t)GUARD + 16384 + (uint64_t)off[k]; t->bytes = (uint32_t)by[k]; t->acc = k == 1 ? CPU_ACCESS_W : CPU_ACCESS_R;
                    uint64_t w0 = t->wrong; cpu_status q = cpu_call(t->c, t->want_rip, &e);
                    ck(q == CPU_ERR_ACCESS && e.rip == t->want_rip && t->wrong == w0, "fault inside a split stub: %s rip %llx want %llx", cpu_status_name(q), (unsigned long long)e.rip, (unsigned long long)t->want_rip);
                }
            }
            /* same host code must have been used, not a fresh region: entering mid-function re-uses blocks only at block starts, so drive the patched function from its start too */
            uint8_t *lo = LAZY + 16384 * 43 - 48; /* +13 crosses into nothing, +45 store crosses into the protected page */
            mprotect(LAZY + 16384 * 42, 16384, PROT_READ | PROT_WRITE); mprotect(LAZY + 16384 * 43, 16384, PROT_NONE);
            for (int i = 0; i < NX; i++) {
                g[CPU_RCX] = (uint64_t)lo; g[CPU_RDX] = 3; g[CPU_RSP] = STK(0); g[CPU_R15] = t->r15 = 5; mprotect(LAZY + 16384 * 43, 16384, PROT_NONE);
                t->want_rip = CROSS + (uint64_t)i * 64 + 4; t->want_addr = (uint64_t)lo + 45; t->bytes = 8; t->acc = CPU_ACCESS_W;
                uint64_t w0 = t->wrong, n0 = t->seen;
                stub_page = (uint64_t)LAZY + 16384 * 43; cpu_status q = cpu_call(t->c, CROSS + (uint64_t)i * 64, &e); stub_page = 0;
                ck(!q && t->seen == n0 + 1 && t->wrong == w0, "patched store faulting in its stub, then retried: %s", e.msg);
                uint64_t o; memcpy(&o, lo + 45, 8); ck(o == 3, "stored across the page edge");
            }
        }
        { /* runtime helpers with a stack frame of their own: REP MOVS/STOS raise at the exact instruction, state intact, host stack intact */
            static const struct { const char *b; unsigned n; } rp[4] = { { "\xF3\xAA", 2 }, { "\xF3\x48\xAB", 3 }, { "\xF3\xA4", 2 }, { "\xF3\x48\xA5", 3 } };
            g = cpu_ctx_gpr(t->c); t->quiet = true;
            for (unsigned k = 0; k < 4; k++) for (int src = 0; src < (k < 2 ? 1 : 2); src++) for (int rep = 0; rep < 20; rep++) {
                uint8_t *p = ARENA + 920000 + k * 64; memcpy(p, "\x49\xFF\xC7", 3); memcpy(p + 3, rp[k].b, rp[k].n); p[3 + rp[k].n] = 0xC3;
                set_state(t, &s, 40); g[CPU_RDI] = src ? (uint64_t)DATA : (uint64_t)GUARD + 32768; g[CPU_RSI] = src ? (uint64_t)GUARD + 32768 : (uint64_t)DATA; memcpy(save, g, sizeof save);
                t->want_rip = (uint64_t)p + 3; t->want_addr = 0; uint64_t w0 = t->wrong, n0 = t->seen;
                cpu_status q = cpu_call(t->c, (uint64_t)p, &e); t->wrong = w0;
                bool same = g[CPU_R15] == save[CPU_R15] + 1 && g[CPU_RSP] == save[CPU_RSP] - 8; for (int i = 0; i < 15; i++) if (i != CPU_RSP) same = same && g[i] == save[i];
                ck(q == CPU_ERR_ACCESS && e.rip == t->want_rip && e.aux >= (uint64_t)GUARD && e.aux < (uint64_t)GUARD + GSZ && t->seen == n0 + 1 && same && fpcr() == fpcr0, "REP string %u src %d: %s rip %llx", k, src, cpu_status_name(q), (unsigned long long)e.rip);
                ck(!cpu_resume(t->c, SLOT_RIP(0, 0) + 64, &e) && g[CPU_RAX] == 0x1234 + g[CPU_R15], "resume after a helper fault");
            }
            t->quiet = false;
        }
        { /* push/pop through BY_HAND: pre/post-index writeback */
            memcpy(ARENA + 910000, "\x49\x89\xE2\x48\x89\xCC\x52\x41\x50\x58\x41\x5B\x49\x89\xE1\x4C\x89\xD4\xC3", 19); /* mov r10,rsp; mov rsp,rcx; push rdx; push r8; pop rax; pop r11; mov r9,rsp; mov rsp,r10; ret */
            g = cpu_ctx_gpr(t->c); t->quiet = true; uint64_t w0 = t->wrong, n0 = t->seen, sp0 = STK(0);
            g[CPU_RSP] = sp0; g[CPU_RCX] = (uint64_t)HAND + 8192; g[CPU_RDX] = 0x1111; g[CPU_R8] = 0x2222;
            cpu_status q = cpu_call(t->c, (uint64_t)ARENA + 910000, &e);
            ck(!q && g[CPU_RAX] == 0x2222 && g[CPU_R11] == 0x1111 && g[CPU_R9] == (uint64_t)HAND + 8192 && g[CPU_RSP] == sp0 && t->seen == n0 + 4, "guest stack served by hand: %s", e.msg);
            uint64_t v[2]; memcpy(v, hand_alias + 8192 - 16, 16); ck(v[0] == 0x2222 && v[1] == 0x1111, "pushed into the alias"); t->wrong = w0; t->quiet = false;
        }
        for (int i = 0; i < NT; i++) cpu_ctx_destroy(ts[i].c);
        cpu_aot_destroy(fa);
    }
    ck(hands > 1000 && hands == hands_done && !hands_wrong, "by-hand brackets: %llu opened, %llu closed on the same thread, %llu wrong", (unsigned long long)hands, (unsigned long long)hands_done, (unsigned long long)hands_wrong);
    printf("  by-hand accesses: %llu opened and closed on the same thread\n", (unsigned long long)hands);
    ck(!cb_foreign, "no fault was attributed to an unknown context");
    /* split-stub pool exhaustion falls back to emulation, never to an endless loop */
    cpu_aot *a = mk((cpu_config){ .cache_size = 262144, .slab_size = 65536, .tso = CPU_TSO_STRICT });
    enum { SITES = 4000 };
    uint8_t *code = ARENA + (32 << 20); memset(code, 0x90, SITES * 16);
    for (int i = 0; i < SITES; i++) memcpy(code + i * 16, i & 1 ? "\x48\x89\x51\x0D\xC3" : "\x48\x8B\x41\x0D\xC3", 5);
    cpu_aot_add_code(a, (uint64_t)code, SITES * 16, 0, NULL, 0);
    cpu_ctx *c = mkc(a, 0); uint64_t *g = cpu_ctx_gpr(c); int good = 0;
    for (int i = 0; i < SITES; i++) {
        uint64_t v = rnd(), o; memcpy(DATA + 13, &v, 8); g[CPU_RCX] = (uint64_t)DATA; g[CPU_RDX] = ~v; g[CPU_RSP] = STK(0);
        cpu_status st = cpu_call(c, (uint64_t)code + (uint64_t)i * 16, NULL); memcpy(&o, DATA + 13, 8);
        good += !st && (i & 1 ? o == ~v : g[CPU_RAX] == v);
    }
    cpu_stats st; cpu_aot_stats(a, &st);
    ck(good == SITES && st.align_emulated > 0 && st.align_patches > 0, "stub pool exhaustion: %d/%d right, %llu patched, %llu emulated", good, SITES, (unsigned long long)st.align_patches, (unsigned long long)st.align_emulated);
    printf("  stub pool exhaustion: %d accesses, %llu patched, %llu emulated, all correct: %s\n", SITES, (unsigned long long)st.align_patches, (unsigned long long)st.align_emulated, good == SITES ? "yes" : "NO");
    cpu_ctx_destroy(c); cpu_aot_destroy(a);
    /* racing first faults on one fresh site, many times */
    for (int r = 0; r < 300; r++) {
        fa = mk((cpu_config){ .cache_size = 1 << 20, .tso = CPU_TSO_STRICT });
        cpu_aot_add_code(fa, CROSS, NX * 64, 0, NULL, 0);
        for (int i = 0; i < NX; i++) cpu_aot_compile(fa, CROSS + (uint64_t)i * 64, NULL);
        void *race(void *); pthread_t th[NT];
        for (int i = 0; i < NT; i++) pthread_create(&th[i], NULL, race, (void *)(intptr_t)i);
        for (int i = 0; i < NT; i++) pthread_join(th[i], NULL);
        cpu_aot_stats(fa, &st); ck(st.align_patches == 3 * NX, "race round %d: %llu patches", r, (unsigned long long)st.align_patches);
        patches += st.align_patches;
        cpu_aot_destroy(fa);
    }
    printf("  %s driver: %llu callback faults, %llu backpatches, 300 rounds of 4 threads racing on fresh sites\n", cpu_aot_fault_mode_active() == CPU_FAULT_MACH ? "Mach" : "signal", (unsigned long long)faults, (unsigned long long)patches);
    munmap(hand_alias, GSZ);
}
void *race(void *p) {
    int t = (int)(intptr_t)p; cpu_ctx *c = mkc(fa, t); uint64_t *g = cpu_ctx_gpr(c); uint8_t *b = DATA + (4 << 20) + 4096 * t;
    for (int i = 0; i < NX; i++) { memset(b, 0, 128); memcpy(b + 13, &(uint64_t){ 5 + (uint64_t)i }, 8); memcpy(b + 30, &(uint32_t){ 9 }, 4); g[CPU_RCX] = (uint64_t)b; g[CPU_RDX] = 77; g[CPU_RSP] = STK(t);
        cpu_status s = cpu_call(c, CROSS + (uint64_t)i * 64, NULL); uint64_t o; memcpy(&o, b + 45, 8); ck(!s && g[CPU_RAX] == 14 + (uint64_t)i && o == 77, "race value"); }
    cpu_ctx_destroy(c); return NULL;
}

/* code pages that fault while the compiler holds its lock */
static _Atomic uint64_t lc_code, lc_data;
static cpu_fault_action lc_cb(void *u, cpu_fault *f) {
    (void)u;
    if (f->addr >= (uint64_t)LAZY && f->addr < (uint64_t)LAZY + GSZ) { /* a guest code page, reached by the compiler with mu held */
        lc_code++; usleep(2000); /* other threads fault meanwhile and must be served afterwards, not deadlock */
        mprotect((void *)(f->addr & ~16383ull), 16384, PROT_READ | PROT_WRITE);
        return f->in_jit || f->can_raise ? CPU_FAULT_NOT_OURS : CPU_FAULT_RETRY;
    }
    lc_data++; return CPU_FAULT_TITLE;
}
static void *lc_thread(void *p) {
    int t = (int)(intptr_t)p; cpu_ctx *c = mkc(fa, t); uint64_t *g = cpu_ctx_gpr(c); cpu_error e;
    for (int i = 0; i < 64; i++) {
        uint8_t *pg = LAZY + 16384 * ((i * 4 + t) % 64);
        g[CPU_RSP] = STK(t); ck(!cpu_call(c, (uint64_t)pg + 32 * (uint64_t)t, &e) && g[CPU_RAX] == 7u + (unsigned)t, "code on a faulting page: %s", e.msg);
        g[CPU_RCX] = (uint64_t)GUARD + 64; g[CPU_RSP] = STK(t); ck(cpu_call(c, SLOT_RIP(0, 1), &e) == CPU_ERR_ACCESS && e.rip == SLOT_RIP(0, 1) + 3, "data fault next to it");
        uint8_t *b = DATA + (4 << 20) + 4096 * t; memset(b, 0, 128); b[13] = 9; g[CPU_RCX] = (uint64_t)b; g[CPU_RSP] = STK(t); ck(!cpu_call(c, CROSS + (uint64_t)i * 64, &e) && g[CPU_RAX] == 9, "split access next to it");
    }
    cpu_ctx_destroy(c); return NULL;
}
static void t_lazycode(void) {
    group = "lazycode";
    build_slots();
    if (mmap(GUARD, GSZ, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) == MAP_FAILED) exit(2);
    for (int r = 0; r < 10; r++) {
        if (mmap(LAZY, GSZ, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) == MAP_FAILED) exit(2);
        for (int pg = 0; pg < 64; pg++) for (int t = 0; t < NT; t++) { uint8_t *p = LAZY + 16384 * pg + 32 * t; *p = 0xB8; uint32_t v = 7u + (unsigned)t; memcpy(p + 1, &v, 4); p[5] = 0xC3; }
        mprotect(LAZY, GSZ, PROT_NONE);
        fa = mk((cpu_config){ .tso = CPU_TSO_STRICT });
        cpu_aot_add_code(fa, (uint64_t)LAZY, GSZ, 0, NULL, 0); cpu_aot_add_code(fa, (uint64_t)ARENA, 1 << 20, 0, NULL, 0); cpu_aot_add_code(fa, CROSS, 1 << 20, 0, NULL, 0);
        cpu_aot_set_fault_cb(fa, lc_cb, NULL);
        pthread_t th[NT]; for (int i = 0; i < NT; i++) pthread_create(&th[i], NULL, lc_thread, (void *)(intptr_t)i); for (int i = 0; i < NT; i++) pthread_join(th[i], NULL);
        cpu_aot_destroy(fa);
    }
    ck(lc_code >= 10 * 64 && lc_data == 10 * 64 * NT, "compiler faults %llu, data faults %llu", (unsigned long long)lc_code, (unsigned long long)lc_data);
    printf("  %llu faults on code bytes with the compile lock held, %llu data faults and the split accesses served around them, no deadlock\n", (unsigned long long)lc_code, (unsigned long long)lc_data);
}

/* a callback that waits for another guest thread which faults itself */
static _Atomic int bl_in; static _Atomic bool bl_second, bl_timeout;
static cpu_fault_action bl_cb(void *u, cpu_fault *f) {
    (void)u;
    if (f->addr == (uint64_t)GUARD + 8192) { bl_second = true; return CPU_FAULT_TITLE; }
    bl_in++;
    for (int i = 0; i < 4000 && !bl_second; i++) usleep(500);
    if (!bl_second) bl_timeout = true;
    return CPU_FAULT_TITLE;
}
static void *bl_thread(void *p) {
    int t = (int)(intptr_t)p; cpu_ctx *c = mkc(fa, t); uint64_t *g = cpu_ctx_gpr(c); cpu_error e;
    if (t == 3) while (bl_in < 3) usleep(100); /* the three others sit in their callbacks now */
    g[CPU_RCX] = (uint64_t)GUARD + (t == 3 ? 8192 : 0); ck(cpu_call(c, SLOT_RIP(0, 0), &e) == CPU_ERR_ACCESS, "blocked callback %d", t);
    cpu_ctx_destroy(c); return NULL;
}
static void t_blocked(void) {
    group = "blocked"; build_slots();
    if (mmap(GUARD, GSZ, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) == MAP_FAILED) exit(2);
    fa = mk((cpu_config){ 0 }); cpu_aot_add_code(fa, (uint64_t)ARENA, 1 << 20, 0, NULL, 0); cpu_aot_set_fault_cb(fa, bl_cb, NULL);
    pthread_t th[NT]; for (int i = 0; i < NT; i++) pthread_create(&th[i], NULL, bl_thread, (void *)(intptr_t)i); for (int i = 0; i < NT; i++) pthread_join(th[i], NULL);
    ck(!bl_timeout, "three callbacks blocked on a fourth thread's fault, which was served");
    cpu_aot_destroy(fa);
}

/* the server pool saturated with split accesses while the compiler, lock held, still has a fault to take
 * 12 threads wait inside translated code; the compile starts and faults on its first code page; that callback releases them, so more split
 * accesses than there are server threads are in flight when the compiler faults again on the second page. A server that ever waited for the
 * compile lock would be stuck here for good. */
enum { SN = 12 };
static volatile uint64_t *sat_flag; static _Atomic int sat_faults; static _Atomic bool sat_done;
static cpu_fault_action sat_cb(void *u, cpu_fault *f) {
    (void)u;
    if (sat_faults++ == 0) { *sat_flag = 1; usleep(50000); }
    mprotect((void *)(f->addr & ~16383ull), 16384, PROT_READ | PROT_WRITE);
    return CPU_FAULT_RETRY;
}
static void *sat_thread(void *p) {
    int t = (int)(intptr_t)p; cpu_ctx *c = mkc(fa, t); uint64_t *g = cpu_ctx_gpr(c); cpu_error e;
    uint8_t *b = DATA + (5 << 20) + 4096 * t; memset(b, 0, 64); b[13] = (uint8_t)t; g[CPU_RCX] = (uint64_t)b; g[CPU_R8] = (uint64_t)sat_flag;
    ck(!cpu_call(c, (uint64_t)ARENA + 64 * (uint64_t)t, &e) && g[CPU_RAX] == (uint64_t)t, "waiting thread %d: %s", t, e.msg);
    cpu_ctx_destroy(c); return NULL;
}
static void *sat_dog(void *p) { (void)p; for (int i = 0; i < 400 && !sat_done; i++) usleep(50000); if (!sat_done) { printf("FAIL [saturate] deadlock\n"); _exit(3); } return NULL; }
static void t_saturate(void) {
    group = "saturate";
    sat_flag = (volatile uint64_t *)(void *)(DATA + (6 << 20));
    pthread_t dog; pthread_create(&dog, NULL, sat_dog, NULL);
    for (int r = 0; r < 5; r++) {
        for (int t = 0; t < SN; t++) memcpy(ARENA + 64 * t, "\x49\x83\x38\x00\x74\xFA\x48\x8B\x41\x0D\xC3", 11); /* 1: cmp qword [r8],0; je 1b; mov rax,[rcx+13]; ret */
        if (mmap(LAZY, GSZ, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) == MAP_FAILED) exit(2);
        uint8_t *f = LAZY + 16384 - 10; memset(f, 0x90, 10); memcpy(f + 10, "\xB8\x07\x00\x00\x00\xC3", 6); /* code across two pages */
        mprotect(LAZY, GSZ, PROT_NONE);
        *sat_flag = 0; sat_faults = 0;
        fa = mk((cpu_config){ .tso = CPU_TSO_STRICT }); cpu_aot_add_code(fa, (uint64_t)ARENA, 4096, 0, NULL, 0); cpu_aot_add_code(fa, (uint64_t)LAZY, GSZ, 0, NULL, 0); cpu_aot_set_fault_cb(fa, sat_cb, NULL);
        pthread_t th[SN]; for (int t = 0; t < SN; t++) { cpu_aot_compile(fa, (uint64_t)ARENA + 64 * (uint64_t)t, NULL); pthread_create(&th[t], NULL, sat_thread, (void *)(intptr_t)t); }
        usleep(20000);
        cpu_ctx *c = mkc(fa, SN); cpu_error e; ck(!cpu_call(c, (uint64_t)f, &e) && (uint32_t)cpu_ctx_gpr(c)[CPU_RAX] == 7, "compile with two faults: %s", e.msg);
        for (int t = 0; t < SN; t++) pthread_join(th[t], NULL);
        cpu_stats st; cpu_aot_stats(fa, &st); ck(st.align_patches == SN && sat_faults == 2, "%llu patches, %d code faults", (unsigned long long)st.align_patches, (int)sat_faults);
        cpu_ctx_destroy(c); cpu_aot_destroy(fa);
    }
    sat_done = true; pthread_join(dog, NULL);
}

/* negative */
extern char **environ;
static int child(const char *mode, const char *arg) {
    char self[1024]; uint32_t n = sizeof self; extern int _NSGetExecutablePath(char *, uint32_t *); _NSGetExecutablePath(self, &n);
    char *av[] = { self, (char *)(uintptr_t)"--crash", (char *)(uintptr_t)mode, fmode == CPU_FAULT_SIGNAL ? (char *)(uintptr_t)"--signal" : NULL, NULL }; (void)arg;
    pid_t p; int st = 0; if (posix_spawn(&p, self, NULL, NULL, av, environ)) return -1;
    for (int i = 0; i < 2000; i++) { if (waitpid(p, &st, WNOHANG) == p) return st; usleep(5000); }
    kill(p, SIGKILL); waitpid(p, &st, 0); return -2; /* hung */
}
static cpu_fault_action cb_not_ours(void *u, cpu_fault *f) { (void)u; (void)f; return CPU_FAULT_NOT_OURS; }
static cpu_fault_action cb_bad_hand(void *u, cpu_fault *f) { (void)u; f->hand = NULL; return CPU_FAULT_BY_HAND; }
static cpu_fault_action cb_title(void *u, cpu_fault *f) { (void)u; (void)f; return CPU_FAULT_TITLE; }
static void crash(const char *mode) {
    arena_init();
    cpu_aot *a = mk((cpu_config){ 0 });
    cpu_aot_add_code(a, (uint64_t)ARENA, 4096, 0, NULL, 0); cpu_ctx *c = mkc(a, 0); uint64_t *g = cpu_ctx_gpr(c);
    memcpy(ARENA, "\x48\x8B\x01\xC3", 4); g[CPU_RCX] = 0x1000;
    if (!strcmp(mode, "nocb")) cpu_call(c, (uint64_t)ARENA, NULL);
    if (!strcmp(mode, "notours")) { cpu_aot_set_fault_cb(a, cb_not_ours, NULL); cpu_call(c, (uint64_t)ARENA, NULL); }
    if (!strcmp(mode, "badhand")) { cpu_aot_set_fault_cb(a, cb_bad_hand, NULL); cpu_call(c, (uint64_t)ARENA, NULL); }
    if (!strcmp(mode, "host")) { cpu_aot_set_fault_cb(a, cb_title, NULL); *(volatile int *)16 = 1; }           /* ordinary bug in host code */
    if (!strcmp(mode, "thunk")) { cpu_aot_set_fault_cb(a, cb_title, NULL); cpu_aot_add_thunk2(a, (uint64_t)ARENA + 64, th_touch, NULL); memcpy(ARENA, "\xEB\x3E", 2); g[CPU_RDX] = 16; cpu_call(c, (uint64_t)ARENA, NULL); } /* TITLE refused inside a callback */
    _exit(0); /* must not get here */
}
static void t_neg(void) {
    group = "neg";
    cpu_error e;
    /* veneer pool exhaustion: 64 KiB slabs reserve 256 veneers. A caller with more distinct far targets stays correct. */
    {
        enum { N = 500 };
        for (uint32_t i = 1; i <= N; i++) emit_fn(i, 40, -1, false);
        uint8_t *p = ARENA; memcpy(p, "\x48\x83\xEC\x08", 4); p += 4; /* f0 calls every one */
        uint8_t *big_f = ARENA + (16 << 20); p = big_f; memcpy(p, "\x48\x83\xEC\x08", 4); p += 4; uint64_t want = 0;
        for (uint32_t i = 1; i <= N; i++) { int32_t rel = (int32_t)(ARENA + i * FN - (p + 5)); *p++ = 0xE8; memcpy(p, &rel, 4); p += 4; want += sum_fn(i, 40); }
        memcpy(p, "\x48\x83\xC4\x08\xC3", 5); p += 5;
        cpu_aot *a = mk((cpu_config){ .cache_size = 8 << 20, .slab_size = 65536 }); /* caller needs ~11 words per call */
        cpu_aot_add_code(a, (uint64_t)big_f, (size_t)(p - big_f), 0, NULL, 0);
        for (uint32_t i = 1; i <= N; i++) { cpu_aot_add_code(a, (uint64_t)ARENA + i * FN, FN, 0, NULL, 0); }
        cpu_ctx *c = mkc(a, 0); uint64_t *g = cpu_ctx_gpr(c); cpu_status s = CPU_OK; bool ok = true;
        for (int r = 0; r < 3 && !s; r++) { g[CPU_RAX] = g[CPU_RCX] = 0; g[CPU_RSP] = STK(0); s = cpu_call(c, (uint64_t)big_f, &e); ok = ok && g[CPU_RAX] == want; }
        cpu_stats st; cpu_aot_stats(a, &st);
        ck(!s && ok, "correct without veneer space: %s", e.msg); ck(st.veneer_full > 0, "pool did run out (%llu veneers, %llu refusals)", (unsigned long long)st.veneers, (unsigned long long)st.veneer_full);
        printf("  neg ok: veneer pool exhausted %llu times, results still exact through the link stub\n", (unsigned long long)st.veneer_full);
        cpu_ctx_destroy(c); cpu_aot_destroy(a);
    }
    /* total cap over many slabs is still enforced, and earlier code keeps working */
    {
        for (uint32_t i = 0; i < 4000; i++) emit_fn(i, 200, -1, false);
        cpu_aot *a = mk((cpu_config){ .cache_size = 1 << 20, .slab_size = 131072 }); cpu_aot_add_code(a, (uint64_t)ARENA, 4000 * FN, 0, NULL, 0);
        cpu_status s = CPU_OK; uint32_t i = 0; for (; i < 4000 && !s; i++) s = cpu_aot_compile(a, (uint64_t)ARENA + i * FN, &e);
        ck(s == CPU_ERR_JIT_FULL && i > 100, "cap over 8 slabs"); cpu_stats st; cpu_aot_stats(a, &st); ck(st.slabs == 8, "8 slabs");
        cpu_ctx *c = mkc(a, 0); uint64_t *g = cpu_ctx_gpr(c); g[CPU_RAX] = g[CPU_RCX] = 0; ck(!cpu_call(c, (uint64_t)ARENA, &e) && g[CPU_RAX] == sum_fn(0, 200), "earlier code survives");
        printf("  neg ok: JIT_FULL at %u functions over %llu slabs, earlier code still runs\n", i, (unsigned long long)st.slabs);
        uint64_t r;
        ck(!cpu_aot_host_to_guest_rip(a, (void *)16, &r) && !cpu_aot_host_to_guest_rip(a, &r, &r), "foreign PCs have no guest RIP");
        cpu_ctx_destroy(c); cpu_aot_destroy(a);
    }
    /* bad configurations */
    ck(!cpu_aot_create(&(cpu_config){ .cache_size = (size_t)1 << 40, .slab_size = 65536 }, &e) && e.status == CPU_ERR_INTERNAL, "too many slabs");
    /* faults nobody claims must kill the process, promptly and with the right signal: no hang, no silent retry */
    static const struct { const char *m; const char *what; } cm[] = { { "nocb", "no callback" }, { "notours", "callback says NOT_OURS" }, { "badhand", "BY_HAND without an alias" }, { "host", "host bug outside guest code" }, { "thunk", "TITLE inside an embedder callback" } };
    for (size_t i = 0; i < sizeof cm / sizeof cm[0]; i++) { int st = child(cm[i].m, NULL); ck(st > 0 && WIFSIGNALED(st) && (WTERMSIG(st) == SIGSEGV || WTERMSIG(st) == SIGBUS), "%s: wait status %x", cm[i].what, (unsigned)st); printf("  neg ok: %-36s -> child killed by signal %d\n", cm[i].what, WIFSIGNALED(st) ? WTERMSIG(st) : -1); }
}
int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    bool neg = false, any = false; const char *cr = NULL;
    for (int i = 1; i < argc; i++) { if (!strcmp(argv[i], "--neg")) neg = true; else if (!strcmp(argv[i], "--signal")) fmode = CPU_FAULT_SIGNAL; else if (!strcmp(argv[i], "--crash") && i + 1 < argc) cr = argv[++i]; else any = true; }
    if (cr) { crash(cr); return 0; }
    arena_init();
    static const struct { const char *n; void (*f)(void); } pos[] = { { "thunks", t_thunks }, { "slabs", t_slabs }, { "faults", t_faults }, { "lazycode", t_lazycode }, { "blocked", t_blocked }, { "saturate", t_saturate } };
    if (neg) t_neg();
    else for (size_t k = 0; k < sizeof pos / sizeof pos[0]; k++) {
        bool want = !any; for (int i = 1; i < argc; i++) want = want || !strcmp(argv[i], pos[k].n);
        if (!want) continue;
        int o = n_ok, f = n_fail; pos[k].f();
        printf("%-8s %d checks, %d failures\n", pos[k].n, n_ok - o + n_fail - f, n_fail - f);
    }
    printf("%s%s: %d passed, %d failed\n", neg ? "NEGATIVE" : "POSITIVE", fmode == CPU_FAULT_SIGNAL ? " (signal fallback)" : "", n_ok, n_fail);
    return n_fail != 0;
}
