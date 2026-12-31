// Entries into translated code from outside (cpu_call), from several threads, while other threads translate.
#include "cpu_aot.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
enum { K = 40000, NT = 8 };
static uint8_t *code; static cpu_aot *a; static atomic_ullong wrong, failed, calls; static atomic_int go, arrived; static int first_bad = -1;
static void one(cpu_ctx *c, uint64_t *g, uint64_t sp, uint32_t i) {
    cpu_error e = {0}; g[CPU_RAX] = ~0ull; g[CPU_RSP] = sp;
    cpu_status st = cpu_call(c, (uint64_t)code + 8ull * i, &e);
    atomic_fetch_add_explicit(&calls, 1, memory_order_relaxed);
    if (st != CPU_OK) atomic_fetch_add(&failed, 1);
    else if (g[CPU_RAX] != i) { if (!atomic_fetch_add(&wrong, 1)) first_bad = (int)i; }
}
static void *th(void *arg) {
    int me = (int)(intptr_t)arg; uint32_t x = 2463534242u * (uint32_t)(me + 1) | 1;
    uint8_t *stk = mmap(NULL, 1 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    cpu_ctx *c = cpu_ctx_create(a); uint64_t *g = cpu_ctx_gpr(c); uint64_t sp = (uint64_t)stk + (1 << 20) - 4096;
    while (!atomic_load(&go)) {}
    for (uint32_t n = 0; n < K; n++) { x ^= x << 13; x ^= x >> 17; x ^= x << 5; one(c, g, sp, x % (K / 2)); }
    atomic_fetch_add(&arrived, 1); while (atomic_load(&arrived) < NT) {}
    for (uint32_t r = 0; r < 6; r++) for (uint32_t i = 0; i < K; i++) one(c, g, sp, (i * 7919u + r) % K);
    cpu_ctx_destroy(c); munmap(stk, 1 << 20);
    return NULL;
}
int main(void) {
    code = mmap(NULL, K * 8, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0); if (code == MAP_FAILED) { perror("mmap"); return 2; }
    for (uint32_t i = 0; i < K; i++) { uint8_t *p = code + 8 * i; p[0] = 0xB8; memcpy(p + 1, &i, 4); p[5] = 0xC3; p[6] = p[7] = 0xCC; }   // mov eax, i; ret
    cpu_error e = {0};
    a = cpu_aot_create(&(cpu_config){.cache_size = 256u << 20, .slab_size = 64u << 20, .tso = CPU_TSO_ELIDED, .tso_rcpc = true, .tso_split_vec = true}, &e);
    if (!a || cpu_aot_add_code(a, (uint64_t)code, K * 8, 0, NULL, 0) != CPU_OK) { printf("FAIL translator: %s\n", e.msg); return 2; }
    pthread_t t[NT]; for (int i = 0; i < NT; i++) pthread_create(&t[i], NULL, th, (void *)(intptr_t)i);
    atomic_store(&go, 1); for (int i = 0; i < NT; i++) pthread_join(t[i], NULL);
    cpu_stats st; cpu_aot_stats(a, &st);
    unsigned long long w = atomic_load(&wrong), f = atomic_load(&failed), n = atomic_load(&calls);
    printf("cpu_entry: %llu entries from %d threads, %llu blocks translated in %llu slabs, %llu wrong results, %llu failed calls\n", n, NT,
           (unsigned long long)st.blocks, (unsigned long long)st.slabs, w, f);
    if (st.blocks < K) { printf("FAIL not every function was translated (%llu of %d)\n", (unsigned long long)st.blocks, K); return 2; }
    if (w || f) { printf("FAIL %llu entries ran another block than the one asked for (first: function %d), %llu calls failed\n", w, first_bad, f); return 1; }
    printf("cpu_entry: ok\n");
    return 0;
}
