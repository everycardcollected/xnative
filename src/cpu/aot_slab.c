/* Code slabs, far-branch veneers, and the compact host-PC -> guest-RIP map. */
#define _DARWIN_C_SOURCE
#include "aot_int.h"
#include <libkern/OSCacheControl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

void jit_write(bool on) { pthread_jit_write_protect_np(!on); }

static void *code_map(size_t len) {
    void *m = mmap(NULL, len, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
    return m == MAP_FAILED ? NULL : m;
}
slab *slab_of(const cpu_aot *a, const void *p) {
    unsigned n = atomic_load_explicit(&a->nslabs, memory_order_acquire);
    for (unsigned i = 0; i < n; i++) {
        slab *s = atomic_load_explicit(&a->slabs[i], memory_order_relaxed);
        if ((uintptr_t)p >= (uintptr_t)s->base && (uintptr_t)p < (uintptr_t)s->base + s->len) return s;
    }
    return NULL;
}
static void make_current(cpu_aot *a, slab *s) {
    a->cs = s;
    a->s_exit_ok = s->s_exit_ok; a->s_exit_err = s->s_exit_err; a->s_dispatch = s->s_dispatch;
    a->s_dispatch_miss = s->s_dispatch_miss; a->s_link = s->s_link; a->s_spill = s->s_spill; a->s_thunk = s->s_thunk;
}
slab *slab_new(cpu_aot *a) {
    unsigned n = atomic_load(&a->nslabs);
    size_t left = a->cfg.cache_size - a->mapped, len = a->cfg.slab_size < left ? a->cfg.slab_size : left;
    if (n == MAX_SLABS || len < 65536) return NULL;
    slab *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    void *m = code_map(len);
    if (!m) { free(s); return NULL; }
    s->base = m; s->len = len;
    size_t slow = len / 8 & ~(size_t)15;   /* a session repairs about 43000 places, up to 80 bytes each */
    size_t ven = a->cfg.cache_size > a->cfg.slab_size ? len / 16 & ~(size_t)15 : 0; /* a lone slab never needs veneers */
    s->slow_end = s->base + len / 4; s->slow_lo = s->slow_cur = s->slow_end - slow / 4;
    s->ven_end = (uint32_t *)((uintptr_t)s->slow_lo & ~(uintptr_t)15); s->ven_lo = s->ven_cur = s->ven_end - ven / 4;
    s->limit = s->ven_lo - 16;
    build_stubs(a, s);
    sys_icache_invalidate(s->base, (size_t)(s->cur - s->base) * 4);
    a->mapped += len;
    atomic_store_explicit(&a->slabs[n], s, memory_order_relaxed);
    atomic_store_explicit(&a->nslabs, n + 1, memory_order_release);
    a->st.slabs = n + 1;
    make_current(a, s);
    return s;
}
/* veneers */
static size_t vhash(uint64_t t, size_t cap) { return (size_t)((t * 0x9E3779B97F4A7C15ull) >> 36) & (cap - 1); }
const uint32_t *reach(cpu_aot *a, uint32_t *site, const uint32_t *to) {
    slab *s = slab_of(a, site);
    if (!s) return NULL;
    if (to >= s->base && to < s->slow_end) return to; /* same slab: always inside +-128 MiB */
    size_t n = (size_t)(s->ven_cur - s->ven_lo) / 4;
    if ((n + 1) * 2 > s->vh_cap) {
        size_t nc = s->vh_cap ? s->vh_cap * 2 : 1024;
        uint32_t *h = calloc(nc, 4);
        if (!h) return NULL;
        for (size_t i = 0; i < n; i++) {
            uint64_t t; memcpy(&t, s->ven_lo + 4 * i + 2, 8);
            size_t k = vhash(t, nc);
            while (h[k]) k = (k + 1) & (nc - 1);
            h[k] = (uint32_t)i + 1;
        }
        free(s->vh); s->vh = h; s->vh_cap = nc;
    }
    uint64_t t = (uint64_t)(uintptr_t)to;
    size_t k = vhash(t, s->vh_cap);
    for (; s->vh[k]; k = (k + 1) & (s->vh_cap - 1)) {
        uint32_t *v = s->ven_lo + 4 * (size_t)(s->vh[k] - 1);
        if (!memcmp(v + 2, &t, 8)) return v;
    }
    if (s->ven_cur + 4 > s->ven_end) { a->st.veneer_full++; return NULL; }
    uint32_t *v = s->ven_cur;
    v[0] = 0x58000050u;         /* ldr x16, #8 */
    v[1] = A_BR(16);
    memcpy(v + 2, &t, 8);
    sys_icache_invalidate(v, 16);
    s->vh[k] = (uint32_t)(v - s->ven_lo) / 4 + 1;
    s->ven_cur += 4; a->st.veneers++;
    return v;
}

/* host PC -> guest RIP
 * per region: 8-byte first RIP, then for every further instruction varint(host words advanced), varint(guest bytes advanced);
 * closed by varint(words to the end of the hot code), which no lookup inside the region can pass */
static uint8_t *put_v(uint8_t *p, uint64_t v) { while (v >= 0x80) { *p++ = (uint8_t)(v | 0x80); v >>= 7; } *p++ = (uint8_t)v; return p; }
static const uint8_t *get_v(const uint8_t *p, uint64_t *v) { unsigned sh = 0; *v = 0; do { *v |= (uint64_t)(*p & 0x7f) << sh; sh += 7; } while (*p++ & 0x80); return p; }
bool map_add(cpu_aot *a, slab *s, uint32_t *host, uint32_t words, const pend_ent *pm, uint32_t n) {
    if (!n || !words) return true;
    if (pm[0].site != host) return false;
    size_t need = 8 + (size_t)n * 15;
    if (!a->blobs || a->blobs->cap - a->blobs->n < need) {
        size_t cap = need > (1u << 20) ? need : 1u << 20;
        blob *b = malloc(sizeof *b + cap);
        if (!b) return false;
        b->next = a->blobs; b->n = 0; b->cap = cap; a->blobs = b;
    }
    uint8_t *st = a->blobs->b + a->blobs->n, *p = st;
    memcpy(p, &pm[0].rip, 8); p += 8;
    for (uint32_t i = 1; i < n; i++) {
        p = put_v(p, (uint64_t)(pm[i].site - pm[i - 1].site));
        p = put_v(p, pm[i].rip - pm[i - 1].rip); /* emission order is address order */
    }
    p = put_v(p, (uint64_t)(host + words - pm[n - 1].site));
    pthread_mutex_lock(&a->pmu);
    if (s->nreg == s->reg_cap) {
        size_t nc = s->reg_cap ? s->reg_cap * 2 : 1024;
        reg_ent *r = realloc(s->reg, nc * sizeof *r);
        if (!r) { pthread_mutex_unlock(&a->pmu); return false; }
        s->reg = r; s->reg_cap = nc;
    }
    s->reg[s->nreg++] = (reg_ent){ host, words, st };
    a->blobs->n += (size_t)(p - st);
    a->st.pcmap_bytes += (uint64_t)(p - st) + sizeof(reg_ent);
    pthread_mutex_unlock(&a->pmu);
    return true;
}
const rep_ent *rep_find(const slab *s, const uint32_t *pc) {
    if (pc < s->slow_lo || pc >= s->slow_cur) return NULL;
    const uint32_t at = (uint32_t)(pc - s->slow_lo);
    size_t lo = 0, hi = s->nrep;
    while (lo < hi) { size_t m = (lo + hi) / 2; if (s->rep[m].at <= at) lo = m + 1; else hi = m; }
    return lo && at < s->rep[lo - 1].at + s->rep[lo - 1].words ? &s->rep[lo - 1] : NULL;
}
bool rep_room(slab *s, uint32_t words) {
    if ((size_t)(s->slow_end - s->slow_cur) < words) return false;
    if (s->nrep == s->rep_cap) {
        size_t nc = s->rep_cap ? s->rep_cap * 2 : 1024;
        rep_ent *r = realloc(s->rep, nc * sizeof *r);
        if (!r) return false;
        s->rep = r; s->rep_cap = nc;
    }
    return true;
}
void rep_note(slab *s, uint32_t *at, uint32_t words, uint32_t *site, uint32_t orig, bool scalar) {
    s->rep[s->nrep++] = (rep_ent){ (uint32_t)(at - s->slow_lo), words, site, orig, scalar };
    s->slow_cur = at + words;
}
bool map_find(cpu_aot *a, const uint32_t *pc, uint64_t *rip) {
    slab *s = slab_of(a, pc);
    bool ok = false;
    if (!s || ((uintptr_t)pc & 3)) return false;
    pthread_mutex_lock(&a->pmu);
    const rep_ent *e = rep_find(s, pc);
    if (e) pc = e->site;   /* code out of line stands for the instruction it was made for */
    size_t lo = 0, hi = s->nreg;
    while (lo < hi) { size_t m = (lo + hi) / 2; if (s->reg[m].host <= pc) lo = m + 1; else hi = m; }
    if (lo && pc < s->reg[lo - 1].host + s->reg[lo - 1].words) {
        const reg_ent *r = &s->reg[lo - 1];
        const uint8_t *p = r->map;
        uint64_t g, h = 0, at = (uint64_t)(pc - r->host);
        memcpy(&g, p, 8); p += 8;
        for (;;) {
            uint64_t dh, dg;
            p = get_v(p, &dh);
            if (h + dh > at) break;
            p = get_v(p, &dg);
            h += dh; g += dg;
        }
        *rip = g; ok = true;
    }
    pthread_mutex_unlock(&a->pmu);
    return ok;
}
bool cpu_aot_host_to_guest_rip(cpu_aot *a, const void *pc, uint64_t *rip) { return map_find(a, pc, rip); }
