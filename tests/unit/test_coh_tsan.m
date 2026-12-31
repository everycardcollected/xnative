// Eight threads on one real Mem and one XnRa (coherence, rows, placed cache), built with the address and the thread sanitizer: real page faults on
// guest addresses beside texAdd, texJoin, texRemove, texRevive, texSync, texEnded, texGpuWroteArea, texRemapExport, texMapped,
// texReclaimRowless and the operations on descriptor rows and the placed cache.
#import <Metal/Metal.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "mem.h"
#include "tex.h"
#include "xn_ra.h"

enum {
  N_PAGES = 16,
  N_BYTES = N_PAGES * MEM_PAGE,
  MAX_SLOTS = 32,
};

typedef struct {
  Mem *mem;
  Tex *tex;
  XnRa *ra;
  uint64_t base_va;
  uint32_t first_page;
  _Atomic int stop;
  _Atomic uint64_t ticket;
  _Atomic uint32_t next_handle;
  _Atomic uint64_t ops_cpu, ops_life, ops_sync, ops_write, ops_map, ops_ra;
  pthread_mutex_t pool_mu;
  TexId live_ids[MAX_SLOTS];
  uint32_t live_handles[MAX_SLOTS];
  uint8_t live_wr[MAX_SLOTS];
} StressCtx;

static uint64_t xorshift64(uint64_t *s) {
  uint64_t x = *s; x ^= x << 13; x ^= x >> 7; x ^= x << 17; return *s = x;
}

static uint64_t on_run(void *ctx, const GpuConvertJob *jobs, uint32_t n) {
  StressCtx *c = (StressCtx *)ctx;
  (void)jobs; (void)n;
  return atomic_fetch_add_explicit(&c->ticket, 1, memory_order_acq_rel) + 1;
}
static void on_gone(void *ctx, uint32_t h, uint32_t st, uint64_t after) {
  (void)ctx; (void)h; (void)st; (void)after;
}
static void on_wait_ticket(void *ctx, uint64_t ticket) {
  StressCtx *c = (StressCtx *)ctx;
  (void)c; (void)ticket;
}
static int on_demat(void *ctx, uint32_t handle, int rowless_only) {
  (void)ctx; (void)handle; (void)rowless_only;
  return 1;
}

// Threads 0..1: Hammer real mem.m fault/mark paths via memFault() + memHostRead/Write.
static void *worker_cpu(void *arg) {
  StressCtx *c = (StressCtx *)arg;
  uint64_t rng = 0x1001ull ^ (uint64_t)(uintptr_t)pthread_self();
  uint32_t tmp = 0;
  uint64_t bad = 0;
  while (!atomic_load_explicit(&c->stop, memory_order_acquire)) {
    // Access pages 0..N_PAGES-5 (pages N_PAGES-4..N_PAGES-1 are cycled by worker_map)
    uint32_t off = (uint32_t)(xorshift64(&rng) % ((N_PAGES - 4) * (MEM_PAGE / 4))) * 4u;
    uint64_t va = c->base_va + off;
    uint32_t acc = (xorshift64(&rng) & 1) ? MEM_W : MEM_R;
    MemVerdict v = memFault(c->mem, va, 4, acc);
    if (v.what == MEM_FAULT_BY_HAND) memFaultDone(c->mem, va, 4);
    if (acc == MEM_W) {
      tmp = (uint32_t)xorshift64(&rng);
      (void)memHostWrite(c->mem, va, &tmp, 4, &bad);
    } else {
      (void)memHostRead(c->mem, va, &tmp, 4, &bad);
    }
    atomic_fetch_add_explicit(&c->ops_cpu, 1, memory_order_relaxed);
  }
  return NULL;
}

// Thread 2: Concurrent texAdd / texJoin / texRemove / texRevive / texActivate / texRetire
static void *worker_life(void *arg) {
  StressCtx *c = (StressCtx *)arg;
  uint64_t rng = 0x2002ull;
  while (!atomic_load_explicit(&c->stop, memory_order_acquire)) {
    uint32_t slot = (uint32_t)(xorshift64(&rng) % MAX_SLOTS);
    uint32_t op = (uint32_t)(xorshift64(&rng) % 10);
    pthread_mutex_lock(&c->pool_mu);
    TexId cur = c->live_ids[slot];
    uint8_t wr = c->live_wr[slot];
    pthread_mutex_unlock(&c->pool_mu);

    if (cur == 0 && op < 6) {
      uint32_t pg = (uint32_t)(xorshift64(&rng) % (N_PAGES - 1));
      uint64_t va = c->base_va + (uint64_t)pg * MEM_PAGE;
      TexDesc td = {.format = 28, .dimension = 2, .width = 128, .height = 128,
                    .depth = 1, .levels = 1, .slices = 1, .samples = 1,
                    .mode = (xorshift64(&rng) & 1) ? 9u : 0u};
      int w = (int)(xorshift64(&rng) % 3);
      uint32_t h = atomic_fetch_add_explicit(&c->next_handle, 1, memory_order_relaxed) + 1;
      TexId tid = 0;
      if (texAdd(c->tex, &td, va, h, 0, w, &tid) == TEX_OK) {
        pthread_mutex_lock(&c->pool_mu);
        if (c->live_ids[slot] == 0) {
          c->live_ids[slot] = tid;
          c->live_handles[slot] = h;
          c->live_wr[slot] = (uint8_t)(w != 0);
          tid = 0;
        }
        pthread_mutex_unlock(&c->pool_mu);
        if (tid) texRemove(c->tex, tid, 0);
      }
    } else if (cur != 0 && op < 3) {
      pthread_mutex_lock(&c->pool_mu);
      TexId rem = c->live_ids[slot];
      c->live_ids[slot] = 0;
      c->live_handles[slot] = 0;
      c->live_wr[slot] = 0;
      pthread_mutex_unlock(&c->pool_mu);
      if (rem) texRemove(c->tex, rem, atomic_load_explicit(&c->ticket, memory_order_acquire));
    } else if (cur != 0 && op < 7) {
      texRevive(c->tex, cur);
    } else if (cur != 0 && wr && op == 7) {
      texActivate(c->tex, cur);
    } else {
      uint32_t pg = (uint32_t)(xorshift64(&rng) % N_PAGES);
      texRetire(c->tex, c->base_va + (uint64_t)pg * MEM_PAGE, MEM_PAGE);
    }
    atomic_fetch_add_explicit(&c->ops_life, 1, memory_order_relaxed);
  }
  return NULL;
}

// Thread 3: Concurrent texSync + texHanded + texEnded
static void *worker_sync(void *arg) {
  StressCtx *c = (StressCtx *)arg;
  GpuConvertJob jobs[64];
  uint64_t last_ended = 0;
  while (!atomic_load_explicit(&c->stop, memory_order_acquire)) {
    uint32_t n = texSync(c->tex, jobs, 64);
    if (n > 64) {
      while (texSync(c->tex, jobs, 64) > 64) {}
    }
    texHanded(c->tex);
    uint64_t t = atomic_fetch_add_explicit(&c->ticket, 1, memory_order_acq_rel) + 1;
    if (t > last_ended) {
      last_ended = t;
      (void)texEnded(c->tex, t, jobs, 64);
    }
    atomic_fetch_add_explicit(&c->ops_sync, 1, memory_order_relaxed);
  }
  return NULL;
}

// Thread 4: Concurrent texGpuWroteArea (tag 1 / tag 3 ticket-end marks) + texReclaimRowless
static void *worker_gpu_write(void *arg) {
  StressCtx *c = (StressCtx *)arg;
  uint64_t rng = 0x4004ull;
  while (!atomic_load_explicit(&c->stop, memory_order_acquire)) {
    uint32_t slot = (uint32_t)(xorshift64(&rng) % MAX_SLOTS);
    pthread_mutex_lock(&c->pool_mu);
    TexId tid = c->live_wr[slot] ? c->live_ids[slot] : 0;
    pthread_mutex_unlock(&c->pool_mu);
    if (tid) {
      const uint64_t t = atomic_load_explicit(&c->ticket, memory_order_acquire) + 1;
      texGpuWroteArea(c->tex, tid, NULL, (xorshift64(&rng) & 1) ? 3 : 1, t);
    }
    if ((xorshift64(&rng) & 15) == 0) {
      (void)texReclaimRowless(c->tex, 4u, on_demat, c);
    }
    atomic_fetch_add_explicit(&c->ops_write, 1, memory_order_relaxed);
  }
  return NULL;
}

// Thread 5: Concurrent texMapped unmap/remap cycling on pages N_PAGES-4..N_PAGES-1
static void *worker_map(void *arg) {
  StressCtx *c = (StressCtx *)arg;
  uint64_t rng = 0x5005ull;
  GpuConvertJob jobs[64];
  uint8_t mapped[4] = {1, 1, 1, 1};
  while (!atomic_load_explicit(&c->stop, memory_order_acquire)) {
    uint32_t k = (uint32_t)(xorshift64(&rng) % 4);
    uint32_t idx = (N_PAGES - 4) + k;
    uint64_t va = c->base_va + (uint64_t)idx * MEM_PAGE;
    uint32_t pg = mapped[k] ? MEM_NONE : (c->first_page + idx);
    mapped[k] = !mapped[k];
    (void)texRemapExport(c->tex, va, &pg, 1, jobs, 64);   // The pre-remap PrivateTwin export
    (void)texMapped(c->tex, va, &pg, 1, jobs, 64);
    atomic_fetch_add_explicit(&c->ops_map, 1, memory_order_relaxed);
  }
  return NULL;
}

// Threads 6..7: Hammer RA descriptor rows, UAV tags, target pins & placed cache on the same XnRa.
static void *worker_ra(void *arg) {
  StressCtx *c = (StressCtx *)arg;
  uint64_t rng = 0x6006ull ^ (uint64_t)(uintptr_t)pthread_self();
  XnRaEffect fx[16];
  while (!atomic_load_explicit(&c->stop, memory_order_acquire)) {
    uint32_t pg = (uint32_t)(xorshift64(&rng) % N_PAGES);
    XnRaPlacedKey key = {
      .va = c->base_va + (uint64_t)pg * MEM_PAGE,
      .bytes = MEM_PAGE, .width = 128, .height = 128,
      .format = 28, .layout = 0, .flags = (uint32_t)(xorshift64(&rng) & 7),
      .depth = 1, .mips = 1, .dim = 3, .samples = 1, .has_stencil = 0,
    };
    uint64_t pid = 0, pptr = 0;
    if (xn_ra_placed_lookup_pin(c->ra, &key, &pid, &pptr)) {
      (void)xn_ra_placed_unpin(c->ra, pid);
    } else {
      XnRaOut out = {0};
      if (xn_ra_create_texture(c->ra, &key, (uint8_t)(key.flags != 0), 1, 0, fx, 16, &out) == XN_RA_OK) {
        uint64_t tid = out.tex_id;
        xn_ra_out_free(&out);
        xn_ra_set_user_data(c->ra, tid, (uint32_t)(pg + 1), 0);
        uint64_t wid = 0, wptr = 0;
        int rrc = xn_ra_placed_register(c->ra, &key, tid, 0x1000ull + pg, &wid, &wptr);
        if (rrc == 1) (void)xn_ra_placed_unpin(c->ra, tid);
        else if (rrc == 0 && wid) (void)xn_ra_placed_unpin(c->ra, wid);

        XnRaViewDesc vd = {.format = 70, .view_type = 2, .levels = 1, .slices = 1};
        XnRaOut bout = {0};
        if (xn_ra_bind_view_row(c->ra, tid, &vd, (uint8_t)(key.flags & 4 ? 1 : 0), 0, 0, fx, 16, &bout) == XN_RA_OK) {
          uint32_t row = bout.row_id, rgen = bout.row_gen;
          xn_ra_out_free(&bout);
          (void)xn_ra_uav_owner_tag(c->ra, row);
          XnRaOut dout = {0};
          xn_ra_drop_row(c->ra, row, rgen, fx, 16, &dout);
          xn_ra_out_free(&dout);
          xn_ra_exec_row_freed(c->ra, row, rgen);
        } else {
          xn_ra_out_free(&bout);
        }
        XnRaOut rout = {0};
        xn_ra_release_texture(c->ra, tid, fx, 16, &rout);
        xn_ra_out_free(&rout);
      } else {
        xn_ra_out_free(&out);
      }
    }
    if ((xorshift64(&rng) & 31) == 0) {
      uint64_t pbuf[32];
      XnRaPtrList plist = {0};
      xn_ra_placed_evict_range(c->ra, c->base_va + (uint64_t)pg * MEM_PAGE, MEM_PAGE, pbuf, 32, &plist);
      xn_ra_ptr_list_free(&plist);
    }
    atomic_fetch_add_explicit(&c->ops_ra, 1, memory_order_relaxed);
  }
  return NULL;
}

int main(void) {
  @autoreleasepool {
    id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    if (!dev) { fprintf(stderr, "FAIL: no Metal device\n"); return 1; }
    MemErr merr = MEM_OK;
    Mem *mem = memCreate((__bridge void *)dev, &merr);
    if (!mem) { fprintf(stderr, "FAIL: memCreate err=%d\n", merr); return 1; }
    uint64_t base_va = 0;
    uint32_t first_page = 0;
    if (memReserve(mem, 0, N_BYTES, MEM_PAGE, MEM_LO, MEM_HI, &base_va) != MEM_OK) {
      fprintf(stderr, "FAIL: memReserve\n"); return 1;
    }
    if (memPages(mem, N_PAGES, 1, &first_page) != MEM_OK) {
      fprintf(stderr, "FAIL: memPages\n"); return 1;
    }
    uint32_t pages[N_PAGES];
    for (uint32_t i = 0; i < N_PAGES; i++) pages[i] = first_page + i;
    if (memMap(mem, base_va, pages, N_PAGES, MEM_R | MEM_W | MEM_GPU_RW) != MEM_OK) {
      fprintf(stderr, "FAIL: memMap\n"); return 1;
    }
    int barrier = 0;
    if (memGpuMap(mem, base_va, pages, N_PAGES, 1) != MEM_OK) {
      fprintf(stderr, "FAIL: memGpuMap\n"); return 1;
    }
    if (memGpuSubmit(mem, NULL, 1, &barrier) != MEM_OK) {
      fprintf(stderr, "FAIL: memGpuSubmit\n"); return 1;
    }
    memGpuEnded(mem, 1, 0);

    Tex *tex = texCreate(mem);
    if (!tex) { fprintf(stderr, "FAIL: texCreate\n"); return 1; }
    XnRa *ra = (XnRa *)texRa(tex);
    if (!ra) { fprintf(stderr, "FAIL: texRa returned NULL\n"); return 1; }
    xn_ra_set_row_capacity(ra, 1024);

    StressCtx ctx;
    memset(&ctx, 0, sizeof ctx);
    ctx.mem = mem; ctx.tex = tex; ctx.ra = ra;
    ctx.base_va = base_va; ctx.first_page = first_page;
    pthread_mutex_init(&ctx.pool_mu, NULL);

    texSetExplicitWrite(tex, 1);
    texSetRun(tex, on_run, &ctx);
    texSetGone(tex, on_gone, &ctx);
    texSetWaitTicket(tex, on_wait_ticket, &ctx);
    texSetDematerialize(tex, on_demat, &ctx);

    pthread_t th[8];
    pthread_create(&th[0], NULL, worker_cpu, &ctx);
    pthread_create(&th[1], NULL, worker_cpu, &ctx);
    pthread_create(&th[2], NULL, worker_life, &ctx);
    pthread_create(&th[3], NULL, worker_sync, &ctx);
    pthread_create(&th[4], NULL, worker_gpu_write, &ctx);
    pthread_create(&th[5], NULL, worker_map, &ctx);
    pthread_create(&th[6], NULL, worker_ra, &ctx);
    pthread_create(&th[7], NULL, worker_ra, &ctx);

    usleep(1200000); // 1.2s of full 8-thread contention.
    atomic_store_explicit(&ctx.stop, 1, memory_order_release);
    for (int i = 0; i < 8; i++) pthread_join(th[i], NULL);

    // Drain any remaining placed entries & verify both RA and Coherence invariants.
    uint64_t dbuf[64];
    XnRaPtrList dlist = {0};
    xn_ra_placed_drain_all(ra, dbuf, 64, &dlist);
    xn_ra_ptr_list_free(&dlist);
    xn_ra_assert_invariants(ra);
    xn_coh_assert_invariants(ra);

    TexCounts tc = texCount(tex);
    printf("PASS test_coh_tsan (8 threads x 1.2s: cpu=%llu life=%llu sync=%llu gwrite=%llu map=%llu ra=%llu faults_r=%llu faults_w=%llu)\n",
           (unsigned long long)atomic_load(&ctx.ops_cpu),
           (unsigned long long)atomic_load(&ctx.ops_life),
           (unsigned long long)atomic_load(&ctx.ops_sync),
           (unsigned long long)atomic_load(&ctx.ops_write),
           (unsigned long long)atomic_load(&ctx.ops_map),
           (unsigned long long)atomic_load(&ctx.ops_ra),
           (unsigned long long)tc.load_faults,
           (unsigned long long)tc.store_faults);

    texDestroy(tex);
    pthread_mutex_destroy(&ctx.pool_mu);
    uint32_t nones[N_PAGES];
    for (uint32_t i = 0; i < N_PAGES; i++) nones[i] = MEM_NONE;
    (void)memGpuMap(mem, base_va, nones, N_PAGES, 2);
    (void)memGpuSubmit(mem, NULL, 2, &barrier);
    memGpuEnded(mem, 2, 0);
    (void)memRelease(mem, base_va, N_BYTES);
    (void)memFree(mem, first_page, N_PAGES);
    memDestroy(mem);
  }
  return 0;
}
