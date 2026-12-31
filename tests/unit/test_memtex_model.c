// Random but repeatable tests of the texture store (src/tex/tex_store.c, tex_layout.c, tex_format.c) against a model of guest memory, CPU only, for
// the address sanitizer.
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

// Minimal deterministic CPU-only Mem mock (implements only the 4 mem* calls tex_store.c uses)
enum {
  M_NPAGES = 8,
  M_PARTS  = M_NPAGES * 4,
  M_BYTES  = M_NPAGES * MEM_PAGE,
};
static const uint64_t M_BASE = MEM_LO + 0x1000000ull;

struct Mem {
  uint8_t bytes[M_BYTES];
  uint8_t lacks[M_PARTS]; // bitmask of MEM_R / MEM_W currently lacking
  _Atomic uint32_t gpu_page[M_NPAGES]; // current GPU page mapped at each VA granule
  pthread_mutex_t mu;
  MemTouch touch;
  void *touch_ctx;
  uint64_t fault_r, fault_w, marks;
};

static Mem g_mem;

static _Thread_local uint64_t g_last_touch_va = 0;
static _Thread_local uint32_t g_last_touch_bytes = 0;
static _Thread_local int g_last_touch_by_hand = 0;
uint64_t memLastTouchRange(uint32_t *bytes, int *allow_by_hand) {
  if (bytes) *bytes = g_last_touch_bytes;
  if (allow_by_hand) *allow_by_hand = g_last_touch_by_hand;
  return g_last_touch_va;
}
uint32_t memLastTouchSrc(void) { return MEM_SRC_CPU; }  // tex_store's FAULT record asks; the model is all CPU
void memSetTouch(Mem *m, MemTouch fn, void *ctx) {
  pthread_mutex_lock(&m->mu);
  m->touch = fn;
  m->touch_ctx = ctx;
  pthread_mutex_unlock(&m->mu);
}
uint32_t memGpuPageAt(Mem *m, uint64_t va) {
  if (va < M_BASE || va >= M_BASE + M_BYTES) return MEM_NONE;
  uint32_t idx = (uint32_t)((va - M_BASE) / MEM_PAGE);
  return atomic_load_explicit(&m->gpu_page[idx], memory_order_acquire);
}
uint32_t memPageAt(Mem *m, uint64_t va) { return memGpuPageAt(m, va); }
const void *memPageBytes(Mem *m, uint32_t page) {
  if (page >= M_NPAGES) return NULL;
  return m->bytes + (size_t)page * MEM_PAGE;
}
const void *memPagePin(Mem *m, uint32_t page) { return memPageBytes(m, page); }
void memPageUnpin(Mem *m, uint32_t page) { (void)m; (void)page; }
int memGpuFailed(Mem *m) { (void)m; return 0; }   // tex_store META_FAULT after a GPU failure
// Page rights that are given back without waiting (as mem.m does, on this model's lacks[]).
MemErr memMarkRevokeRead(Mem *m, const uint32_t *pages, uint32_t n, uint32_t parts) {
  pthread_mutex_lock(&m->mu);
  for (uint32_t i = 0; i < n; i++)
    for (uint32_t p = 0; p < 4; p++)
      if ((parts >> p & 1u) && pages[i] < M_NPAGES && (m->lacks[pages[i] * 4 + p] & MEM_W)) m->lacks[pages[i] * 4 + p] |= MEM_R;
  pthread_mutex_unlock(&m->mu);
  return MEM_OK;
}
MemErr memMark(Mem *m, const uint32_t *pages, uint32_t n, uint32_t parts, uint32_t rights) {
  pthread_mutex_lock(&m->mu);
  m->marks++;
  uint8_t lacks = (rights & MEM_W) ? 0 : (rights & MEM_R) ? MEM_W : (MEM_R | MEM_W);
  for (uint32_t i = 0; i < n; i++) {
    uint32_t pg = pages[i];
    if (pg >= M_NPAGES) continue;
    for (uint32_t p = 0; p < 4; p++) {
      if (!(parts & (1u << p))) continue;
      m->lacks[pg * 4 + p] = lacks;
    }
  }
  pthread_mutex_unlock(&m->mu);
  return MEM_OK;
}

// Simulate a CPU read or write to [va, va+len) honoring memMark protections via touch()
static void cpu_access_check(Mem *m, uint64_t va, uint64_t len, uint32_t access) {
  uint64_t off0 = va - M_BASE;
  uint64_t off1 = off0 + len;
  uint32_t p0 = (uint32_t)(off0 / 16384ull);
  uint32_t p1 = (uint32_t)((off1 - 1ull) / 16384ull);
  for (uint32_t gp = p0; gp <= p1; gp++) {
    if (m->lacks[gp] & access) {
      if (access == MEM_R) m->fault_r++; else m->fault_w++;
      if (!m->touch) { fprintf(stderr, "FATAL: fault with no touch handler!\n"); abort(); }
      uint64_t p_lo = (uint64_t)gp * 16384ull, p_hi = p_lo + 16384ull;
      uint64_t a0 = off0 > p_lo ? off0 : p_lo;
      uint64_t a1 = off1 < p_hi ? off1 : p_hi;
      g_last_touch_va = M_BASE + a0;
      g_last_touch_bytes = (uint32_t)(a1 - a0);
      g_last_touch_by_hand = (len <= 64u) ? 1 : 0;
      int ok = m->touch(m->touch_ctx, gp / 4u, gp % 4u, access);
      if (ok == 1) {
        m->lacks[gp] &= (uint8_t)(access == MEM_W ? 0 : ~MEM_R);
      } else if (ok >= 0x10) {
        uint32_t pg = gp / 4u;
        uint32_t mask = (uint32_t)ok & 0xFu;
        uint8_t keep = (uint8_t)(access == MEM_W ? 0 : ~MEM_R);
        for (uint32_t k = 0; k < 4; k++) {
          if (mask & (1u << k)) m->lacks[pg * 4u + k] &= keep;
        }
      }
      // ok == 2: served BY_HAND without lifting page protection.
    }
  }
}

// Software Texture Twin + Reference Oracle
enum { MAX_TWINS = 64 };
typedef struct {
  int in_use;
  int removed;
  int writable;   // texAdd's: 0 RO, 1 undefined, 2 preserve CPU
  uint32_t handle;
  TexId id;
  uint64_t va;
  TexDesc desc;
  TexLayout layout;
  uint32_t bpp;
  uint8_t *twin; // linear W*H*bpp
} Twin;

// The model of tickets in flight (run_seed's async mode). GPU tickets complete later, in any order that respects their footprints: TICKET T: at put,
// the uploads texSync hands out (guest -> twin; T executes them before its own writes), then T's GPU write of one texture: tag 1 (RTV / copy: marked
// Gpu at put, stamped with T's arrival) or tag 3 (UAV: marked at T's end with texGpuWroteArea(tag 3, tk_max = T's arrival)). Landing T = its GPU
// execution: the uploads, 8 texel writes into the twin (and the oracle), then T's end mark. Two pending tickets whose footprints (written texture
// bytes + upload job ranges) overlap land in ticket order (one in-order GPU timeline per resource). texEnded follows the ended watermark (every
// ticket below the oldest pending one). The guest waits every pending ticket whose footprint overlaps the bytes before any CPU access (accessing them
// earlier is guest UB); a neighbour access in a shared 16 KiB part waits nothing. A fault readback is the coherence's only way to see a pending
// write: the all-HW TexRun waits every pending ticket, the scoped lane (texSetRunScoped) those with arrival <= the storage's producer epoch (flags
// set: all-HW).
enum { PEND_MAX = 8 };
typedef struct {
  uint64_t ticket, arrival, rng, va, bytes;
  uint32_t handle, njobs;
  TexId id;
  uint8_t tag;
  GpuConvertJob *jobs;   // T's uploads (texSync at put), executed before its writes
} Pend;
typedef struct {
  uint64_t enq, landed, tag1, tag3, up_jobs, guard_waits, alias_waits, nbr_reads, nbr_writes, rb_all, rb_all_waited,
      rb_scoped, rb_scoped_left, rb_fallback;
  uint64_t pt[XN_COH_PT_NSTATS];   // TexConvStats.pt
} AsyncStats;

typedef struct {
  Tex *tex;
  Twin twins[MAX_TWINS];
  uint32_t next_handle;
  uint64_t ticket, ended;
  uint8_t shadow[M_BYTES]; // ground-truth byte oracle of guest RAM.
  int drop_convert_fault;  // --neg seeded fault injection
  // async mode (run_seed_ex am bits: 1 on, 2 scoped readback lane, 4 neg-nowait, 8 neg-scope, 16 neg-no-tag3)
  int am, neg_nowait, neg_scope, neg_notag3;
  uint64_t arrivals;
  Pend pend[PEND_MAX]; int npend;
  AsyncStats st;
} Harness;
static void land_all(Harness *h);

static Twin *find_twin(Harness *h, uint32_t handle) {
  for (int i = 0; i < MAX_TWINS; i++) {
    if (h->twins[i].in_use && h->twins[i].handle == handle) return &h->twins[i];
  }
  return NULL;
}

static void exec_convert_job(Harness *h, const GpuConvertJob *j) {
  if (h->drop_convert_fault && j->to_title) return; // seeded fault.
  Twin *tw = find_twin(h, j->texture);
  if (!tw) { fprintf(stderr, "FATAL: convert job for unknown handle %u\n", j->texture); abort(); }
  uint32_t x0 = j->param[6] & 0xffffu;
  uint32_t y0 = j->param[6] >> 16;
  uint32_t w  = j->param[7] & 0xffffu;
  uint32_t he = j->param[7] >> 16;
  for (uint32_t y = y0; y < y0 + he && y < tw->desc.height; y++) {
    for (uint32_t x = x0; x < x0 + w && x < tw->desc.width; x++) {
      uint64_t toff = texTexel(&tw->desc, &tw->layout, 0, j->level, x, y, 0);
      uint64_t gva = tw->va + toff;
      if (gva < j->va || gva + tw->bpp > j->va + j->bytes) continue;
      if (gva < M_BASE || gva + tw->bpp > M_BASE + M_BYTES) {
        fprintf(stderr, "FATAL: texel OOB gva=0x%llx\n", (unsigned long long)gva); abort();
      }
      uint8_t *gp = g_mem.bytes + (gva - M_BASE);
      uint8_t *tp = tw->twin + ((size_t)y * tw->desc.width + x) * tw->bpp;
      if (j->to_title) memcpy(gp, tp, tw->bpp);
      else             memcpy(tp, gp, tw->bpp);
    }
  }
}

// texEnded in ticket order up to `w` (the ended watermark); its jobs run at once.
static void ended_to(Harness *h, uint64_t w) {
  if (w <= h->ended) return;
  GpuConvertJob ej[64];
  uint32_t en = texEnded(h->tex, w, ej, 64);
  h->ended = w;
  for (uint32_t i = 0; i < en && i < 64; i++) exec_convert_job(h, &ej[i]);
}

static uint64_t on_run_back(void *ctx, const GpuConvertJob *jobs, uint32_t n) {
  Harness *h = (Harness *)ctx;
  if (h->am) {   // the all-HW readback waits every in-flight ticket (--neg-nowait: dropped)
    h->st.rb_all++;
    if (h->npend && !h->neg_nowait) { h->st.rb_all_waited++; land_all(h); }
  } else {
    land_all(h);
  }
  h->ticket++;
  if (getenv("XN_MODEL_TRACE_ASYNC"))
    for (uint32_t i = 0; i < n; i++)
      printf("    RB h=%u va=0x%llx bytes=%llu to_title=%u\n", jobs[i].texture, (unsigned long long)jobs[i].va,
             (unsigned long long)jobs[i].bytes, jobs[i].to_title);
  for (uint32_t i = 0; i < n; i++) exec_convert_job(h, &jobs[i]);
  return h->ticket;
}

static void on_gone(void *ctx, uint32_t handle, uint32_t stencil, uint64_t after) {
  (void)stencil; (void)after;
  Harness *h = (Harness *)ctx;
  Twin *tw = find_twin(h, handle);
  if (tw) {
    free(tw->twin);
    memset(tw, 0, sizeof *tw);
  }
}

static uint64_t xorshift64(uint64_t *s) {
  uint64_t x = *s;
  x ^= x << 13; x ^= x >> 7; x ^= x << 17;
  return *s = x;
}

static void sync_and_run(Harness *h) {
  land_all(h);
  GpuConvertJob jobs[128];
  uint32_t n = texSync(h->tex, jobs, 128);
  texHanded(h->tex);
  if (n) {
    h->ticket++;
    for (uint32_t i = 0; i < n; i++) exec_convert_job(h, &jobs[i]);
    ended_to(h, h->ticket);
  }
}

// texSync may leave a read-only texture's Cpu parts deferred (superseded by a newer overlapping
// RO texture, rowless, unviewed mips). gfx settles them with texSyncOneMipsCause* after texRevive when a use is announced
// (gfx_desc.c SRV / CopyDescriptors, gfx_resource.c revive, gfx_queue.c sync_tex), so the model's GPU uses do too.
// Not modelled: a draw through an unchanged shader-visible descriptor, which announces nothing.
// --neg-no-sync-one drops the call: the deferred bytes then read stale (the control proves deferral is exercised).
static int g_neg_no_sync_one;
typedef struct { GpuConvertJob *at; uint32_t n, cap; } JobBuf;
static void sync_one_collect_cb(void *ctx, const GpuConvertJob *jobs, uint32_t n) {
  JobBuf *b = (JobBuf *)ctx;
  if (n > b->cap - b->n) { fprintf(stderr, "FATAL: sync-one job overflow\n"); abort(); }
  memcpy(b->at + b->n, jobs, (size_t)n * sizeof *jobs);
  b->n += n;
}
// Appends the deferred uploads of `id` to jobs[n..cap); returns the new count.
static uint32_t sync_one_collect(Harness *h, TexId id, GpuConvertJob *jobs, uint32_t n, uint32_t cap) {
  if (g_neg_no_sync_one) return n;
  JobBuf b = {.at = jobs, .n = n, .cap = cap};
  (void)texSyncOneMipsCause(h->tex, id, UINT32_MAX, TEX_REVIVE_OTHER, sync_one_collect_cb, &b);
  return b.n;
}
// A synchronous GPU use of `id`: revive, the global sync, then the texture's own deferred parts.
static void gpu_use(Harness *h, TexId id) {
  texRevive(h->tex, id);
  sync_and_run(h);
  GpuConvertJob jobs[128];
  const uint32_t n = sync_one_collect(h, id, jobs, 0, 128);
  if (!n) return;
  h->ticket++;
  for (uint32_t i = 0; i < n; i++) exec_convert_job(h, &jobs[i]);
  ended_to(h, h->ticket);
}

// tickets in flight
static uint64_t async_epoch(void *ctx) { return ((Harness *)ctx)->arrivals; }
static int rng_overlap(uint64_t a, uint64_t an, uint64_t b, uint64_t bn) { return a < b + bn && b < a + an; }
// 1: pending p's footprint (its texture bytes, its upload job ranges) overlaps [va, va + bytes).
static int pend_hits(const Pend *p, uint64_t va, uint64_t bytes) {
  if (rng_overlap(p->va, p->bytes, va, bytes)) return 1;
  for (uint32_t k = 0; k < p->njobs; k++) if (rng_overlap(p->jobs[k].va, p->jobs[k].bytes, va, bytes)) return 1;
  return 0;
}
static int pend_pend(const Pend *p, const Pend *q) {
  if (pend_hits(p, q->va, q->bytes)) return 1;
  for (uint32_t k = 0; k < q->njobs; k++) if (pend_hits(p, q->jobs[k].va, q->jobs[k].bytes)) return 1;
  return 0;
}
static int pend_find(const Harness *h, uint64_t ticket) {
  for (int i = 0; i < h->npend; i++) if (h->pend[i].ticket == ticket) return i;
  return -1;
}
static void async_twin_writes(Harness *h, Twin *tw, uint64_t *rng, int n) {
  for (int k = 0; k < n; k++) {
    uint32_t x = (uint32_t)(xorshift64(rng) % tw->desc.width);
    uint32_t y = (uint32_t)(xorshift64(rng) % tw->desc.height);
    uint32_t val = (uint32_t)xorshift64(rng);
    memcpy(tw->twin + ((size_t)y * tw->desc.width + x) * 4u, &val, 4);
    uint64_t toff = texTexel(&tw->desc, &tw->layout, 0, 0, x, y, 0);
    memcpy(h->shadow + (tw->va + toff - M_BASE), &val, 4);
  }
}
// T executes: its uploads, its writes, its end (the tag-3 mark; --neg-no-tag3: dropped), then the ended watermark.
static void land_idx(Harness *h, int idx) {
  Pend p = h->pend[idx];
  h->pend[idx] = h->pend[--h->npend];
  for (uint32_t k = 0; k < p.njobs; k++) exec_convert_job(h, &p.jobs[k]);
  free(p.jobs);
  Twin *tw = find_twin(h, p.handle);
  if (!tw || !tw->twin) { fprintf(stderr, "FATAL: ticket %llu lands on gone handle %u\n", (unsigned long long)p.ticket, p.handle); abort(); }
  async_twin_writes(h, tw, &p.rng, 8);
  if (p.tag == 3 && !h->neg_notag3) texGpuWroteArea(h->tex, p.id, NULL, 3, p.arrival);
  h->st.landed++;
  uint64_t lo = UINT64_MAX;
  for (int i = 0; i < h->npend; i++) if (h->pend[i].ticket < lo) lo = h->pend[i].ticket;
  ended_to(h, lo == UINT64_MAX ? h->ticket : lo - 1);
  if (getenv("XN_MODEL_TRACE_ASYNC")) printf("    LAND h=%u t=%llu tag=%u\n", p.handle, (unsigned long long)p.ticket, p.tag);
}
// Land `ticket` after every older pending ticket whose footprint overlaps it (transitively).
static void land_ticket(Harness *h, uint64_t ticket) {
  for (;;) {
    const int idx = pend_find(h, ticket);
    if (idx < 0) return;
    int pred = -1;
    for (int j = 0; j < h->npend; j++)
      if (h->pend[j].ticket < ticket && pend_pend(&h->pend[j], &h->pend[idx]) &&
          (pred < 0 || h->pend[j].ticket < h->pend[pred].ticket)) pred = j;
    if (pred < 0) { land_idx(h, idx); return; }
    land_ticket(h, h->pend[pred].ticket);
  }
}
static void land_all(Harness *h) {
  while (h->npend) {
    int lo = 0;
    for (int i = 1; i < h->npend; i++) if (h->pend[i].ticket < h->pend[lo].ticket) lo = i;
    land_idx(h, lo);
  }
}
// The guest waits every pending ticket whose footprint overlaps [va, va + len) before touching those bytes.
static void land_over(Harness *h, uint64_t va, uint64_t len) {
  for (;;) {
    int lo = -1;
    for (int i = 0; i < h->npend; i++)
      if (pend_hits(&h->pend[i], va, len) && (lo < 0 || h->pend[i].ticket < h->pend[lo].ticket)) lo = i;
    if (lo < 0) return;
    h->st.guard_waits++;
    land_ticket(h, h->pend[lo].ticket);
  }
}
// The scoped readback lane: wait the items with arrival <= epoch (--neg-scope: < epoch); flags / no epoch: all-HW.
static uint64_t on_run_scoped(void *ctx, const GpuConvertJob *jobs, uint32_t n, uint64_t epoch, uint32_t flags,
                              int *out_scoped) {
  Harness *h = (Harness *)ctx;
  if (flags || !epoch) {
    h->st.rb_fallback++;
    *out_scoped = 0;
    if (!h->neg_nowait) land_all(h);
  } else {
    h->st.rb_scoped++;
    *out_scoped = 1;
    for (;;) {
      int lo = -1;
      for (int i = 0; i < h->npend && !h->neg_nowait; i++) {
        const uint64_t a = h->pend[i].arrival;
        if ((h->neg_scope ? a < epoch : a <= epoch) && (lo < 0 || h->pend[i].ticket < h->pend[lo].ticket)) lo = i;
      }
      if (lo < 0) break;
      land_ticket(h, h->pend[lo].ticket);
    }
    if (h->npend) h->st.rb_scoped_left++;
  }
  h->ticket++;
  for (uint32_t i = 0; i < n; i++) exec_convert_job(h, &jobs[i]);
  return h->ticket;
}
// An alias switch: before GPU work on tw is put, the guest waits the in-flight writes of every OTHER texture sharing
// bytes with tw. The byte oracle wants tw to show an alias's write, but a tag-3 write is marked only at its ticket's
// end: tw's revive / uploads at put cannot see it (each storage has its own twin), so without the wait tw reads the
// pre-write bytes (model restriction; D3D12 leaves an alias's contents undefined after a switch anyway).
static void alias_wait(Harness *h, const Twin *tw) {
  for (;;) {
    int lo = -1;
    for (int i = 0; i < h->npend; i++)
      if (h->pend[i].handle != tw->handle && rng_overlap(h->pend[i].va, h->pend[i].bytes, tw->va, tw->layout.bytes) &&
          (lo < 0 || h->pend[i].ticket < h->pend[lo].ticket)) lo = i;
    if (lo < 0) return;
    h->st.alias_waits++;
    land_ticket(h, h->pend[lo].ticket);
  }
}
static Twin *async_pick(Harness *h, uint64_t *rng) {
  int cands[MAX_TWINS], nc = 0;
  for (int i = 0; i < MAX_TWINS; i++) if (h->twins[i].in_use && !h->twins[i].removed) cands[nc++] = i;
  return nc ? &h->twins[cands[xorshift64(rng) % (uint64_t)nc]] : NULL;
}
// A guarded guest CPU access of [M_BASE + off, + len): reads are checked against the oracle (1 on a mismatch), writes
// store random words into guest memory and the oracle.
static int guest_access(Harness *h, uint64_t off, uint64_t len, uint32_t access, uint64_t *rng) {
  if (h->am) land_over(h, M_BASE + off, len);
  cpu_access_check(&g_mem, M_BASE + off, len, access);
  if (access == MEM_W) {
    for (uint64_t k = 0; k < len; k += 4) {
      uint32_t v = (uint32_t)xorshift64(rng);
      memcpy(g_mem.bytes + off + k, &v, 4);
      memcpy(h->shadow + off + k, &v, 4);
    }
    return 0;
  }
  if (!memcmp(g_mem.bytes + off, h->shadow + off, len)) return 0;
  if (getenv("XN_MODEL_TRACE_ASYNC"))
    for (uint64_t k = 0; k < len; k += 4)
      if (memcmp(g_mem.bytes + off + k, h->shadow + off + k, 4)) {
        uint32_t g = 0, w = 0;
        memcpy(&g, g_mem.bytes + off + k, 4); memcpy(&w, h->shadow + off + k, 4);
        printf("    MISMATCH va=0x%llx got=0x%08x want=0x%08x\n", (unsigned long long)(M_BASE + off + k), g, w);
        break;
      }
  return 1;
}
// TICKET: put T writing one live texture (its uploads handed out now); it lands later.
static void async_op_ticket(Harness *h, uint64_t *rng) {
  Twin *tw = async_pick(h, rng);
  if (!tw || h->npend >= PEND_MAX) return;
  alias_wait(h, tw);
  texRevive(h->tex, tw->id);
  GpuConvertJob jobs[256];
  uint32_t n = texSync(h->tex, jobs, 128);
  texHanded(h->tex);
  n = sync_one_collect(h, tw->id, jobs, n, 256);
  h->arrivals++;   // T's item is put
  Pend *p = &h->pend[h->npend++];
  memset(p, 0, sizeof *p);
  p->ticket = ++h->ticket; p->arrival = h->arrivals; p->rng = xorshift64(rng) | 1u;
  p->va = tw->va; p->bytes = tw->layout.bytes; p->handle = tw->handle; p->id = tw->id;
  // Tag 3 (a UAV's end mark) only on a writable storage: gfx adds a storage with UAV / RT / DS flags writable, and
  // only a writable one keeps the CPU-store snapshot the end mark of a Cpu part merges with (coherence gpu_wrote_ep).
  p->tag = (tw->writable && (xorshift64(rng) & 1u)) ? 3u : 1u;
  if (n) {
    p->jobs = malloc((size_t)n * sizeof *jobs);
    if (!p->jobs) abort();
    memcpy(p->jobs, jobs, (size_t)n * sizeof *jobs);
    p->njobs = n;
    h->st.up_jobs += n;
  }
  if (p->tag == 1) { texGpuWroteArea(h->tex, tw->id, NULL, 1, h->arrivals); h->st.tag1++; }   // marked at put
  else h->st.tag3++;
  h->st.enq++;
  if (getenv("XN_MODEL_TRACE_ASYNC"))
  {
    printf("    PUT h=%u t=%llu arr=%llu tag=%u uploads=%u\n", p->handle, (unsigned long long)p->ticket,
           (unsigned long long)p->arrival, p->tag, n);
    for (uint32_t k = 0; k < n; k++)
      printf("      up h=%u va=0x%llx bytes=%llu\n", jobs[k].texture, (unsigned long long)jobs[k].va, (unsigned long long)jobs[k].bytes);
  }
}
// LAND: a random pending ticket completes (after its overlapping predecessors), then the guest reads its texture.
static int async_op_land(Harness *h, uint64_t *rng) {
  if (!h->npend) return 0;
  const Pend p = h->pend[xorshift64(rng) % (uint64_t)h->npend];
  land_ticket(h, p.ticket);
  const Twin *tw = find_twin(h, p.handle);
  if (!tw || tw->removed) return 0;
  return guest_access(h, tw->va - M_BASE, tw->layout.bytes, MEM_R, rng);
}
// NBR: the guest reads / writes a word next to (not on) a pending ticket's texture in a 16 KiB part they share: legal
// with the ticket in flight (no wait for it), so only a fault readback can order it against the pending write.
static int async_op_nbr(Harness *h, uint64_t *rng, uint32_t access) {
  if (!h->npend) return 0;
  const Pend *p = &h->pend[xorshift64(rng) % (uint64_t)h->npend];
  const uint64_t lo = p->va & ~16383ull, end = p->va + p->bytes, hi = (end + 16383ull) & ~16383ull;
  uint64_t a = 0, b = 0;
  const int pick_hi = (int)(xorshift64(rng) & 1u);
  if ((pick_hi || p->va == lo) && end < hi) { a = end; b = hi; }
  else if (p->va > lo) { a = lo; b = p->va; }
  if (b <= a || a < M_BASE || b > M_BASE + M_BYTES) return 0;
  const uint64_t off = a - M_BASE + ((xorshift64(rng) % ((b - a) / 4u)) * 4u);
  if (access == MEM_W) h->st.nbr_writes++; else h->st.nbr_reads++;
  return guest_access(h, off, 4, access, rng);
}

static AsyncStats g_async_tot;
// --coalesce: every seed's Tex widens upload ranges (XNATIVE_CONV_COALESCE=1: both | LEVEL); totals.
static uint32_t g_coalesce;
static uint64_t g_widen[3];
static int run_seed_ex(uint64_t seed, int steps, int drop_fault, int no_remove, int explicit_w, int verbose, uint64_t *out_fr, uint64_t *out_fw, int am);
static int run_seed(uint64_t seed, int steps, int drop_fault, int no_remove, int explicit_w, int verbose, uint64_t *out_fr, uint64_t *out_fw) {
  return run_seed_ex(seed, steps, drop_fault, no_remove, explicit_w, verbose, out_fr, out_fw, 0);
}
static int run_seed_ex(uint64_t seed, int steps, int drop_fault, int no_remove, int explicit_w, int verbose, uint64_t *out_fr, uint64_t *out_fw, int am) {
  memset(&g_mem, 0, sizeof g_mem);
  pthread_mutex_init(&g_mem.mu, NULL);
  for (uint32_t i = 0; i < M_NPAGES; i++) atomic_store_explicit(&g_mem.gpu_page[i], i, memory_order_relaxed);
  Harness h;
  memset(&h, 0, sizeof h);
  h.next_handle = 1;
  h.drop_convert_fault = drop_fault;
  h.tex = texCreate(&g_mem);
  if (explicit_w) texSetExplicitWrite(h.tex, 1);
  if (g_coalesce) texSetConvCoalesce(h.tex, g_coalesce);
  texSetRun(h.tex, on_run_back, &h);
  texSetGone(h.tex, on_gone, &h);
  if (am) {
    h.am = 1; h.neg_nowait = (am & 4) != 0; h.neg_scope = (am & 8) != 0; h.neg_notag3 = (am & 16) != 0;
    texSetRbEpoch(h.tex, async_epoch, &h);
    if (am & 2) texSetRunScoped(h.tex, on_run_scoped, &h);
  }

  uint64_t rng = seed * 0x9e3779b97f4a7c15ull + (am ? 0x5bd1e995ull : 1ull);
  // Seed initial memory
  for (uint32_t i = 0; i < M_BYTES; i += 4) {
    uint32_t v = (uint32_t)xorshift64(&rng);
    memcpy(g_mem.bytes + i, &v, 4);
    memcpy(h.shadow + i, &v, 4);
  }

  // Formats and sizes that fill their tiles without holes in the 16 KiB parts: DXGI_FORMAT_R8G8B8A8_UNORM = 28 (4 bpp): mode 0 (linear): 64x64 (16
  // KiB), 128x64 (32 KiB), 128x128 (64 KiB) mode 9 (64KB_S): 128x128 (64 KiB), 256x128 (128 KiB)
  static const struct { uint32_t w, h, mode; } configs[5] = {
    {64, 64, 0}, {128, 64, 0}, {128, 128, 0}, {128, 128, 9}, {256, 128, 9},
  };

  int err = 0;
  for (int step = 0; step < steps && !err; step++) {
    // Async mode: ops 100..149 (TICKET 25, LAND 13, NBR read 6, NBR write 6) beside the other 100.
    uint64_t op = xorshift64(&rng) % (am ? 150u : 100u);
    if (am) h.arrivals++;
    if (op >= 100) {
      if (verbose > 1) printf("  step %d ASYNC_OP %llu npend=%d\n", step, (unsigned long long)op, h.npend);
      if (op < 125) async_op_ticket(&h, &rng);
      else if (op < 138) err = async_op_land(&h, &rng);
      else if (op < 144) err = async_op_nbr(&h, &rng, MEM_R);
      else err = async_op_nbr(&h, &rng, MEM_W);
      if (err && verbose) fprintf(stderr, "SEED %llu step %d ASYNC op %llu CPU-READ MISMATCH\n", (unsigned long long)seed, step, (unsigned long long)op);
    } else if (op < 22) {
      // Create a new texture (possibly overlapping existing or removed texture)
      int slot = -1;
      for (int i = 0; i < MAX_TWINS; i++) if (!h.twins[i].in_use) { slot = i; break; }
      if (slot < 0) continue;
      if (am) {   // async: few live textures, so pending tickets' neighbours and footprints stay distinct
        int live = 0;
        for (int i = 0; i < MAX_TWINS; i++) live += h.twins[i].in_use && !h.twins[i].removed;
        if (live >= 4) continue;
      }
      uint32_t ci = (uint32_t)(xorshift64(&rng) % 5);
      TexDesc d = {
        .format = 28, .dimension = 2,
        .width = configs[ci].w, .height = configs[ci].h, .depth = 1,
        .levels = 1, .slices = 1, .samples = 1, .mode = configs[ci].mode,
      };
      TexLayout lay = {0};
      char why[96] = {0};
      if (texLayout(&d, &lay, why) != TEX_OK || lay.bytes > M_BYTES) continue;
      uint64_t max_off = M_BYTES - lay.bytes;
      uint64_t align = (d.mode == 0) ? 256ull : 16384ull; // exercise 16 KiB false-sharing on linear textures.
      uint64_t off = ((xorshift64(&rng) % ((max_off / align) + 1ull)) * align);
      if (off + lay.bytes > M_BYTES) off = 0;
      uint64_t va = M_BASE + off;
      // Skip creating a duplicate live storage at the exact same (va, w, h, mode)
      int dup = 0;
      for (int i = 0; i < MAX_TWINS; i++) {
        if (h.twins[i].in_use && !h.twins[i].removed && h.twins[i].va == va &&
            h.twins[i].desc.width == d.width && h.twins[i].desc.height == d.height &&
            h.twins[i].desc.mode == d.mode) { dup = 1; break; }
      }
      if (dup) continue;
      int writable = (int)(xorshift64(&rng) % 3); // 0=RO(CPU), 1=WR(undefined->GPU), 2=WR(preserve CPU)
      // Async: the guest reuses memory only after the GPU work writing it finished (doing it earlier is guest UB:
      // the oracle cannot order a ticket's late end mark against the new texture's initial contents).
      if (h.am) land_all(&h);
      uint32_t handle = h.next_handle++;
      TexId tid = 0;
      if (texAdd(h.tex, &d, va, handle, 0, writable, &tid) != TEX_OK) continue;
      Twin *tw = &h.twins[slot];
      tw->in_use = 1; tw->removed = 0; tw->handle = handle; tw->id = tid;
      tw->va = va; tw->desc = d; tw->layout = lay; tw->bpp = 4; tw->writable = writable;
      tw->twin = calloc(1, (size_t)d.width * d.height * 4u);
      if (verbose > 1) printf("  step %d ADD h=%u id=%u va=0x%llx bytes=%llu %ux%u m=%u wr=%d\n", step, handle, tid, (unsigned long long)va, (unsigned long long)lay.bytes, d.width, d.height, d.mode, writable);
      if (writable == 1) {
        // Contract: writable==1 means undefined initial contents; twin (zeros) is authoritative.
        for (uint32_t y = 0; y < d.height; y++) {
          for (uint32_t x = 0; x < d.width; x++) {
            uint64_t toff = texTexel(&d, &lay, 0, 0, x, y, 0);
            memset(h.shadow + (va - M_BASE) + toff, 0, 4);
          }
        }
      }
      // Sync immediately so twin pulls guest bytes if needed
      sync_and_run(&h);
    } else if (op < 40 && !no_remove) {
      // Remove a live texture (leaving GPU data possibly resident)
      int cands[MAX_TWINS], nc = 0;
      for (int i = 0; i < MAX_TWINS; i++) if (h.twins[i].in_use && !h.twins[i].removed) cands[nc++] = i;
      if (!nc) continue;
      Twin *tw = &h.twins[cands[xorshift64(&rng) % (uint64_t)nc]];
      if (verbose > 1) printf("  step %d REM h=%u id=%u\n", step, tw->handle, tw->id);
      if (h.am) land_over(&h, tw->va, tw->layout.bytes);   // the guest frees it after the GPU work on it
      tw->removed = 1;
      texRemove(h.tex, tw->id, h.ticket);
    } else if (op < 62) {
      // GPU writes random pixels to a live texture twin.
      int cands[MAX_TWINS], nc = 0;
      for (int i = 0; i < MAX_TWINS; i++) if (h.twins[i].in_use && !h.twins[i].removed) cands[nc++] = i;
      if (!nc) continue;
      Twin *tw = &h.twins[cands[xorshift64(&rng) % (uint64_t)nc]];
      if (verbose > 1) printf("  step %d GPU_W h=%u id=%u va=0x%llx\n", step, tw->handle, tw->id, (unsigned long long)tw->va);
      if (h.am) alias_wait(&h, tw);
      gpu_use(&h, tw->id);
      texGpuWroteArea(h.tex, tw->id, NULL, 1, 0);
      sync_and_run(&h);
      // Write 16 random texels to twin AND update shadow oracle.
      for (int k = 0; k < 16; k++) {
        uint32_t x = (uint32_t)(xorshift64(&rng) % tw->desc.width);
        uint32_t y = (uint32_t)(xorshift64(&rng) % tw->desc.height);
        uint32_t val = (uint32_t)xorshift64(&rng);
        memcpy(tw->twin + ((size_t)y * tw->desc.width + x) * 4u, &val, 4);
        uint64_t toff = texTexel(&tw->desc, &tw->layout, 0, 0, x, y, 0);
        uint64_t gva = tw->va + toff;
        memcpy(h.shadow + (gva - M_BASE), &val, 4);
      }
      // Also bump ticket so texEnded sees GPU write finished
      h.ticket++;
      ended_to(&h, h.ticket);
    } else if (op < 78) {
      // GPU reads a live texture twin -> verify every texel against shadow oracle.
      int cands[MAX_TWINS], nc = 0;
      for (int i = 0; i < MAX_TWINS; i++) if (h.twins[i].in_use && !h.twins[i].removed) cands[nc++] = i;
      if (!nc) continue;
      Twin *tw = &h.twins[cands[xorshift64(&rng) % (uint64_t)nc]];
      if (verbose > 1) printf("  step %d GPU_R h=%u id=%u\n", step, tw->handle, tw->id);
      if (h.am) alias_wait(&h, tw);
      gpu_use(&h, tw->id);
      for (uint32_t y = 0; y < tw->desc.height && !err; y++) {
        for (uint32_t x = 0; x < tw->desc.width; x++) {
          uint64_t toff = texTexel(&tw->desc, &tw->layout, 0, 0, x, y, 0);
          uint64_t gva = tw->va + toff;
          uint32_t got = 0, want = 0;
          memcpy(&got, tw->twin + ((size_t)y * tw->desc.width + x) * 4u, 4);
          memcpy(&want, h.shadow + (gva - M_BASE), 4);
          if (got != want) {
            if (verbose)
              fprintf(stderr, "SEED %llu step %d GPU-READ MISMATCH tex=%u (%ux%u mode=%u) (%u,%u) va=0x%llx got=0x%08x want=0x%08x\n",
                      (unsigned long long)seed, step, tw->handle, tw->desc.width, tw->desc.height, tw->desc.mode,
                      x, y, (unsigned long long)gva, got, want);
            err = 1;
            break;
          }
        }
      }
    } else if (op < 90) {
      // CPU write (either 4B partial or 16 KiB whole-part DirectStorage style)
      int whole = (xorshift64(&rng) & 3) == 0;
      uint64_t len = whole ? 16384ull : 4ull;
      uint64_t off = whole ? ((xorshift64(&rng) % M_PARTS) * 16384ull) : ((xorshift64(&rng) % (M_BYTES / 4)) * 4ull);
      if (verbose > 1) printf("  step %d CPU_W off=0x%llx len=%llu\n", step, (unsigned long long)off, (unsigned long long)len);
      (void)guest_access(&h, off, len, MEM_W, &rng);
    } else {
      // CPU read -> verify against shadow oracle.
      uint64_t off = (xorshift64(&rng) % (M_BYTES / 4)) * 4ull;
      if (h.am) land_over(&h, M_BASE + off, 4);
      cpu_access_check(&g_mem, M_BASE + off, 4, MEM_R);
      uint32_t got = 0, want = 0;
      memcpy(&got, g_mem.bytes + off, 4);
      memcpy(&want, h.shadow + off, 4);
      if (got != want) {
        if (verbose)
          fprintf(stderr, "SEED %llu step %d CPU-READ MISMATCH off=0x%llx got=0x%08x want=0x%08x\n",
                  (unsigned long long)seed, step, (unsigned long long)off, got, want);
        err = 1;
      }
    }
  }

  // Final full memory CPU read verification (async: after every pending ticket has landed)
  if (!err && h.npend) land_all(&h);
  if (!err) {
    for (uint32_t gp = 0; gp < M_PARTS && !err; gp++) {
      cpu_access_check(&g_mem, M_BASE + (uint64_t)gp * 16384ull, 16384ull, MEM_R);
      if (memcmp(g_mem.bytes + (size_t)gp * 16384u, h.shadow + (size_t)gp * 16384u, 16384u) != 0) {
        if (verbose) fprintf(stderr, "SEED %llu FINAL CPU-MEM MISMATCH part %u\n", (unsigned long long)seed, gp);
        err = 1;
      }
    }
  }

  // Cleanup
  if (out_fr) *out_fr += g_mem.fault_r;
  if (out_fw) *out_fw += g_mem.fault_w;
  if (am) {
    for (int i = 0; i < h.npend; i++) free(h.pend[i].jobs);
    h.npend = 0;
    AsyncStats *a = &g_async_tot, *b = &h.st;
    a->enq += b->enq; a->landed += b->landed; a->tag1 += b->tag1; a->tag3 += b->tag3; a->up_jobs += b->up_jobs;
    a->guard_waits += b->guard_waits; a->alias_waits += b->alias_waits;
    a->nbr_reads += b->nbr_reads; a->nbr_writes += b->nbr_writes;
    a->rb_all += b->rb_all; a->rb_all_waited += b->rb_all_waited; a->rb_scoped += b->rb_scoped;
    a->rb_scoped_left += b->rb_scoped_left; a->rb_fallback += b->rb_fallback;
    TexConvStats cs;
    texConvStats(h.tex, &cs);
    for (int k = 0; k < XN_COH_PT_NSTATS; k++) a->pt[k] += cs.pt[k];
  }
  {
    TexConvStats ws;
    texConvStats(h.tex, &ws);
    g_widen[0] += ws.widen_merges; g_widen[1] += ws.widen_levels; g_widen[2] += ws.widen_jobs;
  }
  texDestroy(h.tex);
  pthread_mutex_destroy(&g_mem.mu);
  for (int i = 0; i < MAX_TWINS; i++) {
    if (h.twins[i].in_use) { free(h.twins[i].twin); h.twins[i].twin = NULL; }
  }
  return err;
}

typedef struct {
  Tex *tex;
  _Atomic int stop;
  _Atomic uint32_t mapped_calls;
} RaceCtx;

static void *race_mapper(void *arg) {
  RaceCtx *rc = (RaceCtx *)arg;
  uint32_t iter = 0;
  while (!atomic_load_explicit(&rc->stop, memory_order_acquire)) {
    uint32_t slot = iter & 3u;
    uint32_t new_pg = (iter & 4u) ? (slot + 4u) : slot;
    atomic_store_explicit(&g_mem.gpu_page[slot], new_pg, memory_order_release);
    GpuConvertJob jobs[64];
    for (uint32_t n = 65; n > 64;) {
      n = texMapped(rc->tex, M_BASE + (uint64_t)slot * MEM_PAGE, &new_pg, 1, jobs, 64);
    }
    atomic_fetch_add_explicit(&rc->mapped_calls, 1, memory_order_relaxed);
    iter++;
  }
  return NULL;
}

static int run_race_test(int rounds) {
  memset(&g_mem, 0, sizeof g_mem);
  pthread_mutex_init(&g_mem.mu, NULL);
  for (uint32_t i = 0; i < M_NPAGES; i++) atomic_store_explicit(&g_mem.gpu_page[i], i, memory_order_relaxed);
  Tex *tex = texCreate(&g_mem);
  texSetExplicitWrite(tex, 1);
  RaceCtx rc = {.tex = tex, .stop = 0, .mapped_calls = 0};
  pthread_t thr;
  if (pthread_create(&thr, NULL, race_mapper, &rc) != 0) abort();

  TexDesc d = {.format = 28, .dimension = 2, .width = 128, .height = 128, .depth = 1, .levels = 1, .slices = 1, .samples = 1, .mode = 0};
  uint32_t h = 1;
  int err = 0;
  for (int r = 0; r < rounds && !err; r++) {
    uint32_t slot = (uint32_t)(r & 3);
    TexId id = 0;
    if (texAdd(tex, &d, M_BASE + (uint64_t)slot * MEM_PAGE, h++, 0, 1, &id) != TEX_OK) { err = 1; break; }
    GpuConvertJob jobs[64];
    (void)texSync(tex, jobs, 64);
    texHanded(tex);
    texGpuWroteArea(tex, id, NULL, 1, 0);
    texRemove(tex, id, (uint64_t)(r + 1));
  }
  atomic_store_explicit(&rc.stop, 1, memory_order_release);
  pthread_join(thr, NULL);

  // At the end: a new texture on slot 0 while the mapper is stopped, a page change with texMapped, then texGpuWroteArea: memMark must hit the page of
  // now.
  uint32_t cur_pg = atomic_load_explicit(&g_mem.gpu_page[0], memory_order_acquire);
  uint32_t next_pg = (cur_pg < 4u) ? (cur_pg + 4u) : (cur_pg - 4u);
  TexId id = 0;
  if (texAdd(tex, &d, M_BASE, h++, 0, 1, &id) != TEX_OK) err = 1;
  atomic_store_explicit(&g_mem.gpu_page[0], next_pg, memory_order_release);
  GpuConvertJob jobs[64];
  (void)texMapped(tex, M_BASE, &next_pg, 1, jobs, 64);
  (void)texSync(tex, jobs, 64);
  texHanded(tex);
  texGpuWroteArea(tex, id, NULL, 1, 0);
  pthread_mutex_lock(&g_mem.mu);
  for (uint32_t p = 0; p < 4; p++) {
    if (g_mem.lacks[next_pg * 4u + p] != (MEM_R | MEM_W)) err = 1;
  }
  pthread_mutex_unlock(&g_mem.mu);
  texRemove(tex, id, (uint64_t)(rounds + 10));

  uint32_t mcalls = atomic_load_explicit(&rc.mapped_calls, memory_order_relaxed);
  texDestroy(tex);
  pthread_mutex_destroy(&g_mem.mu);
  printf("test_memtex_model --race: rounds=%d mapped_calls=%u %s\n", rounds, mcalls, err ? "FAIL" : "PASS");
  return err;
}

// Dirty ranges joined (backwards and mixed), deliver() in several pieces, texSyncOneMipsCause()'s short way, and tiling there and back on the CPU in several
// modes.
static int run_fastpath_unit_tests(void) {
  memset(&g_mem, 0, sizeof g_mem);
  pthread_mutex_init(&g_mem.mu, NULL);
  for (uint32_t i = 0; i < M_NPAGES; i++) atomic_store_explicit(&g_mem.gpu_page[i], i, memory_order_relaxed);

  Tex *tex = texCreate(&g_mem);
  texSetExplicitWrite(tex, 1);

  // Two 128 KiB (2-page) linear textures at page 0..1 (A) and page 2..3 (B).
  TexDesc td = {.format = 28, .dimension = 2, .width = 256, .height = 128,
                .depth = 1, .levels = 1, .slices = 1, .samples = 1, .mode = 0};
  TexId idA = 0, idB = 0;
  if (texAdd(tex, &td, M_BASE, 1, 0, 0, &idA) != TEX_OK) return 1;
  if (texAdd(tex, &td, M_BASE + 2 * MEM_PAGE, 2, 0, 0, &idB) != TEX_OK) return 1;
  GpuConvertJob jobs[64];
  uint32_t init_n = texSync(tex, jobs, 64);
  texHanded(tex);
  if (init_n != 2) { fprintf(stderr, "FAIL: expected 2 coalesced init jobs, got %u\n", init_n); return 1; }

  // CPU writes backwards and in turns over the parts of A and B: A part 7 (page 1 part 3), B part 7, A part 6, B part 6, ..., A part 0, B part 0.
  for (int k = 7; k >= 0; k--) {
    uint64_t offA = (uint64_t)k * 16384ull;
    uint64_t offB = 2 * MEM_PAGE + (uint64_t)k * 16384ull;
    cpu_access_check(&g_mem, M_BASE + offA, 4, MEM_W);
    cpu_access_check(&g_mem, M_BASE + offB, 4, MEM_W);
  }
  uint32_t cn = texSync(tex, jobs, 64);
  texHanded(tex);
  if (cn != 2) {
    fprintf(stderr, "FAIL: reverse/interleaved dirty ranges should coalesce to 2 jobs (1 per tex), got %u\n", cn);
    return 1;
  }
  if (jobs[0].bytes != 2 * MEM_PAGE || jobs[1].bytes != 2 * MEM_PAGE) {
    fprintf(stderr, "FAIL: coalesced job bytes mismatch (%llu, %llu)\n",
            (unsigned long long)jobs[0].bytes, (unsigned long long)jobs[1].bytes);
    return 1;
  }

  // Test texSyncOneMipsCause() fast-skip on clean texture (0 jobs) and dirty single texture (1 coalesced job).
  if (texSyncOneMipsCause(tex, idA, UINT32_MAX, TEX_REVIVE_OTHER, NULL, NULL) != 0) {
    fprintf(stderr, "FAIL: clean texSyncOne should return 0\n");
    return 1;
  }
  cpu_access_check(&g_mem, M_BASE + 16384ull, 4, MEM_W);
  cpu_access_check(&g_mem, M_BASE, 4, MEM_W);
  if (texSyncOneMipsCause(tex, idA, UINT32_MAX, TEX_REVIVE_OTHER, NULL, NULL) != 1) {
    fprintf(stderr, "FAIL: dirty texSyncOne should coalesce 2 adjacent parts into 1 job\n");
    return 1;
  }

  // Rights are given for 64 KiB at once: touching parts 0 and 2 of pages 0 and 1 makes only 2 write faults, and one job of 128 KiB.
  uint64_t fw0 = g_mem.fault_w;
  cpu_access_check(&g_mem, M_BASE + 0 * 16384ull, 4, MEM_W);
  cpu_access_check(&g_mem, M_BASE + 2 * 16384ull, 4, MEM_W);
  cpu_access_check(&g_mem, M_BASE + 4 * 16384ull, 4, MEM_W);
  cpu_access_check(&g_mem, M_BASE + 6 * 16384ull, 4, MEM_W);
  if (g_mem.fault_w - fw0 != 2) {
    fprintf(stderr, "FAIL: batched 64 KiB grant expected 2 faults across 2 pages, got %llu\n",
            (unsigned long long)(g_mem.fault_w - fw0));
    return 1;
  }
  uint32_t bn = texSync(tex, jobs, 64);
  texHanded(tex);
  if (bn != 1 || jobs[0].bytes != 2 * MEM_PAGE) {
    fprintf(stderr, "FAIL: batched 64 KiB grant expected 1 coalesced 128 KiB job, got %u (%llu B)\n",
            bn, bn ? (unsigned long long)jobs[0].bytes : 0ull);
    return 1;
  }

  // Test multi-chunk deliver() O(1) cursor with small drain batch size (max=1) across 4 disjoint textures.
  TexId idC = 0, idD = 0;
  if (texAdd(tex, &td, M_BASE + 4 * MEM_PAGE, 3, 0, 0, &idC) != TEX_OK) return 1;
  if (texAdd(tex, &td, M_BASE + 6 * MEM_PAGE, 4, 0, 0, &idD) != TEX_OK) return 1;
  (void)texSync(tex, jobs, 64);
  texHanded(tex);
  cpu_access_check(&g_mem, M_BASE + 0 * MEM_PAGE, 4, MEM_W);
  cpu_access_check(&g_mem, M_BASE + 2 * MEM_PAGE, 4, MEM_W);
  cpu_access_check(&g_mem, M_BASE + 4 * MEM_PAGE, 4, MEM_W);
  cpu_access_check(&g_mem, M_BASE + 6 * MEM_PAGE, 4, MEM_W);
  GpuConvertJob one;
  uint32_t drained = 0;
  uint64_t prev_va = 0;
  for (;;) {
    uint32_t rem = texSync(tex, &one, 1);
    if (!rem) break;
    if (drained > 0 && one.va <= prev_va) {
      fprintf(stderr, "FAIL: multi-chunk deliver ordering broken\n");
      return 1;
    }
    prev_va = one.va;
    drained++;
    if (rem == 1) break;
  }
  texHanded(tex);
  texRemove(tex, idC, 1);
  texRemove(tex, idD, 1);
  if (drained != 4) {
    fprintf(stderr, "FAIL: multi-chunk deliver expected 4 jobs, got %u\n", drained);
    return 1;
  }

  // Test CPU texTile / texUntile bit-exact roundtrip across 256B (1), 4KB (5), 64KB (9, 27), 256KB (31) tile modes.
  static const uint32_t modes[] = {0, 1, 5, 9, 27, 31};
  for (size_t mi = 0; mi < sizeof modes / sizeof *modes; mi++) {
    TexDesc sd = {.format = 28, .dimension = 2, .width = 128, .height = 64,
                  .depth = 1, .levels = 1, .slices = 1, .samples = 1, .mode = modes[mi]};
    TexLayout sl = {0};
    if (texLayout(&sd, &sl, NULL) != TEX_OK) continue;
    size_t lin_sz = (size_t)sd.width * sd.height * 4u;
    uint8_t *src = malloc(lin_sz);
    uint8_t *tiled = calloc(1, (size_t)sl.bytes);
    uint8_t *dst = calloc(1, lin_sz);
    for (size_t b = 0; b < lin_sz; b++) src[b] = (uint8_t)((b * 37u + mi * 13u) & 0xffu);
    int ok = (texTile(&sd, &sl, 0, 0, src, sd.width * 4u, tiled) == TEX_OK &&
              texUntile(&sd, &sl, 0, 0, tiled, dst, sd.width * 4u) == TEX_OK &&
              memcmp(src, dst, lin_sz) == 0);
    free(src); free(tiled); free(dst);
    if (!ok) {
      fprintf(stderr, "FAIL: texTile/texUntile roundtrip failed for mode %u\n", modes[mi]);
      texDestroy(tex);
      pthread_mutex_destroy(&g_mem.mu);
      return 1;
    }
  }

  texRemove(tex, idA, 1);
  texRemove(tex, idB, 1);
  texDestroy(tex);
  pthread_mutex_destroy(&g_mem.mu);
  return 0;
}

typedef struct {
  uint32_t handle[16];
  int      flags[16];
  uint32_t count;
} MockDematLog;

static int mock_demat_cb(void *ctx, uint32_t handle, int flags) {
  MockDematLog *log = (MockDematLog *)ctx;
  if (log->count < 16u) {
    log->handle[log->count] = handle;
    log->flags[log->count] = flags;
    log->count++;
  }
  return 1;
}

static int run_row_safe_demat_unit_tests(void) {
  memset(&g_mem, 0, sizeof g_mem);
  pthread_mutex_init(&g_mem.mu, NULL);
  for (uint32_t p = 0; p < M_NPAGES; p++) atomic_store(&g_mem.gpu_page[p], p);
  Tex *tex = texCreate(&g_mem);
  XnRa *ra = (XnRa *)texRa(tex);
  if (!ra || !tex) return 1;
  xn_ra_set_row_capacity(ra, 64);
  texSetExplicitWrite(tex, 1);
  MockDematLog dlog = {0};
  texSetDematerialize(tex, mock_demat_cb, &dlog);

  TexDesc td = {.format = 28, .dimension = 2, .width = 128, .height = 128,
                .depth = 1, .levels = 1, .slices = 1, .samples = 1, .mode = 0};
  TexDesc td2 = {.format = 28, .dimension = 2, .width = 128, .height = 256,
                 .depth = 1, .levels = 1, .slices = 1, .samples = 1, .mode = 0};
  GpuConvertJob jobs[64];

  // Live RO twin (page 0) — must never dematerialize.
  TexId idLive = 0, idUro = 0, idUwr = 0, idSro = 0, idOver = 0;
  if (texAdd(tex, &td, M_BASE + 0 * MEM_PAGE, 700, 0, 0, &idLive) != TEX_OK) return 1;
  // UnmappedRo twin (page 1) with live SRV row.
  if (texAdd(tex, &td, M_BASE + 1 * MEM_PAGE, 701, 0, 0, &idUro) != TEX_OK) return 1;
  // UnmappedWr twin (page 2) with a live SRV row.
  if (texAdd(tex, &td, M_BASE + 2 * MEM_PAGE, 702, 0, 1, &idUwr) != TEX_OK) return 1;
  // Partially-unmapped + SupersededStale RO twin (pages 3..4) with live SRV row.
  if (texAdd(tex, &td2, M_BASE + 3 * MEM_PAGE, 703, 0, 0, &idSro) != TEX_OK) return 1;
  (void)texSync(tex, jobs, 64);
  texHanded(tex);

  // Bind RA surfaces + live descriptor rows.
  XnRaViewDesc vd = {.format = 87, .view_type = 2, .base_level = 0, .levels = 1, .base_slice = 0, .slices = 1};
  XnRaEffect fx[8];
  XnRaOut out = {0};
  uint64_t raUro = 0, raUwr = 0, raSro = 0;
  uint32_t uroRow = 0, uroGen = 0, sroRow = 0, sroGen = 0;
  {
    XnRaPlacedKey k = {.va = M_BASE + 1 * MEM_PAGE, .bytes = MEM_PAGE, .width = 128, .height = 128, .format = 28, .depth = 1, .mips = 1, .dim = 3, .samples = 1};
    if (xn_ra_create_texture(ra, &k, 0, 0, 0, fx, 8, &out) != XN_RA_OK) return 1;
    raUro = out.tex_id; xn_ra_out_free(&out);
    xn_ra_set_user_data(ra, raUro, idUro, 0);
    if (xn_ra_bind_view_row(ra, raUro, &vd, 0, 0, 0, fx, 8, &out) != XN_RA_OK) return 1;
    uroRow = out.row_id; uroGen = out.row_gen; xn_ra_out_free(&out);

    k.va = M_BASE + 2 * MEM_PAGE;
    if (xn_ra_create_texture(ra, &k, 1, 0, 0, fx, 8, &out) != XN_RA_OK) return 1;
    raUwr = out.tex_id; xn_ra_out_free(&out);
    xn_ra_set_user_data(ra, raUwr, idUwr, 0);
    if (xn_ra_bind_view_row(ra, raUwr, &vd, 0, 0, 0, fx, 8, &out) != XN_RA_OK) return 1;
    xn_ra_out_free(&out);

    k.va = M_BASE + 3 * MEM_PAGE; k.bytes = 2 * MEM_PAGE; k.height = 256;
    if (xn_ra_create_texture(ra, &k, 0, 0, 0, fx, 8, &out) != XN_RA_OK) return 1;
    raSro = out.tex_id; xn_ra_out_free(&out);
    xn_ra_set_user_data(ra, raSro, idSro, 0);
    if (xn_ra_bind_view_row(ra, raSro, &vd, 0, 0, 0, fx, 8, &out) != XN_RA_OK) return 1;
    sroRow = out.row_id; sroGen = out.row_gen;
    xn_ra_out_free(&out);
  }

  // Unmap page 1 (idUro), page 2 (idUwr), and page 3 (slot 0 of idSro).
  uint32_t none_pg = MEM_NONE;
  atomic_store(&g_mem.gpu_page[1], MEM_NONE);
  (void)texMapped(tex, M_BASE + 1 * MEM_PAGE, &none_pg, 1, jobs, 64);
  atomic_store(&g_mem.gpu_page[2], MEM_NONE);
  (void)texMapped(tex, M_BASE + 2 * MEM_PAGE, &none_pg, 1, jobs, 64);
  atomic_store(&g_mem.gpu_page[3], MEM_NONE);
  (void)texMapped(tex, M_BASE + 3 * MEM_PAGE, &none_pg, 1, jobs, 64);
  // Immediate texMapped is rowless-only: row-bearing twins must not demat yet.
  if (dlog.count != 0) {
    fprintf(stderr, "FAIL: immediate texMapped should not demat row-bearing twins (count=%u)\n", dlog.count);
    return 1;
  }

  // Supersede page 4 (slot 1 of idSro) with a newer writable twin.
  if (texAdd(tex, &td, M_BASE + 4 * MEM_PAGE, 704, 0, 1, &idOver) != TEX_OK) return 1;

  // Sweep 1 (grace=2): observes all candidates -> 0 demats.
  if (texReclaimRowless(tex, 2, mock_demat_cb, &dlog) != 0) {
    fprintf(stderr, "FAIL: sweep 1 with grace=2 should observe only\n");
    return 1;
  }
  if (texReclaimRowless(tex, 2, mock_demat_cb, &dlog) != 0 || dlog.count != 0) {
    fprintf(stderr, "FAIL: rowless-only sweep dematerialized a row-bearing twin (count=%u)\n", dlog.count);
    return 1;
  }
  // Sweep 3 (grace=2): mapped SupersededStale RO 703 stays protected while its SRV row is live.
  if (texReclaimRowless(tex, 2, mock_demat_cb, &dlog) != 0 || dlog.count != 0) {
    fprintf(stderr, "FAIL: mapped SupersededStale RO 703 with live SRV row must NOT demat (count=%u)\n", dlog.count);
    return 1;
  }
  // Without 703's SRV row (exec_row_freed) its storage goes too, counted as ROWLESS.
  if (xn_ra_drop_row(ra, sroRow, sroGen, fx, 8, &out) != XN_RA_OK) return 1;
  xn_ra_out_free(&out);
  xn_ra_exec_row_freed(ra, sroRow, sroGen);
  uint32_t n3 = texReclaimRowless(tex, 2, mock_demat_cb, &dlog);
  int saw703 = 0;
  for (uint32_t i = 0; i < dlog.count; i++) {
    if (dlog.handle[i] == 703 &&
        dlog.flags[i] == (XN_COH_DEMAT_ROWLESS | XN_COH_DEMAT_ALLOW_WRITTEN | XN_COH_DEMAT_REQUIRE_IDLE))
      saw703 = 1;
  }
  if (n3 != 1 || dlog.count != 1 || !saw703) {
    fprintf(stderr, "FAIL: rowless SupersededStale RO 703 expected ROWLESS demat, got n=%u count=%u\n", n3, dlog.count);
    return 1;
  }

  uint32_t pg1 = 1, pg2 = 2;
  atomic_store(&g_mem.gpu_page[1], pg1);
  (void)texMapped(tex, M_BASE + 1 * MEM_PAGE, &pg1, 1, jobs, 64);
  atomic_store(&g_mem.gpu_page[2], pg2);
  (void)texMapped(tex, M_BASE + 2 * MEM_PAGE, &pg2, 1, jobs, 64);
  // Concurrent row drop on 701 leaves it in Releasing state (blocks re-demat until exec_row_freed).
  if (xn_ra_drop_row(ra, uroRow, uroGen, fx, 8, &out) != XN_RA_OK) return 1;
  xn_ra_out_free(&out);
  atomic_store(&g_mem.gpu_page[1], MEM_NONE);
  (void)texMapped(tex, M_BASE + 1 * MEM_PAGE, &none_pg, 1, jobs, 64);
  if (texReclaimRowless(tex, 0, mock_demat_cb, &dlog) != 0) {
    fprintf(stderr, "FAIL: releasing row must block demat until exec_row_freed\n");
    return 1;
  }
  xn_ra_exec_row_freed(ra, uroRow, uroGen);
  if (texReclaimRowless(tex, 0, mock_demat_cb, &dlog) != 1) {
    fprintf(stderr, "FAIL: rowless unmapped twin must demat after exec_row_freed\n");
    return 1;
  }

  // Mapped live twin (700) must never demat.
  if (texReclaimRowless(tex, 0, mock_demat_cb, &dlog) != 0) {
    fprintf(stderr, "FAIL: mapped live twin must never dematerialize\n");
    return 1;
  }

  // Texture 701, without rows and storage, mapped again at page 1: no upload jobs for it, and texRevive + texSyncOneMipsCause must still upload the page.
  atomic_store(&g_mem.gpu_page[1], pg1);
  uint32_t j_zombie = texMapped(tex, M_BASE + 1 * MEM_PAGE, &pg1, 1, jobs, 64);
  if (j_zombie != 0) {
    fprintf(stderr, "FAIL: remapping tracked-rowless gpu_lost zombie must emit 0 jobs, got %u\n", j_zombie);
    return 1;
  }
  texRevive(tex, idUro);
  uint32_t j_rev = texSyncOneMipsCause(tex, idUro, UINT32_MAX, TEX_REVIVE_OTHER, NULL, NULL);
  if (j_rev == 0) {
    fprintf(stderr, "FAIL: texRevive+texSyncOne on skipped zombie must emit upload jobs\n");
    return 1;
  }

  // Two writable targets on the same memory (pages 5 and 6 share physical page 5), both with RTV pins and live SRV rows: texGpuWroteArea makes one Stale
  // -> Gpu and the other SupersededStale, whose storage can go.
  atomic_store(&g_mem.gpu_page[5], 5u);
  atomic_store(&g_mem.gpu_page[6], 5u);
  TexId idRtA = 0, idRtB = 0;
  if (texAdd(tex, &td, M_BASE + 5 * MEM_PAGE, 710, 0, 2, &idRtA) != TEX_OK) return 1;
  if (texAdd(tex, &td, M_BASE + 6 * MEM_PAGE, 711, 0, 2, &idRtB) != TEX_OK) return 1;
  (void)texSync(tex, jobs, 64);
  texHanded(tex);
  uint32_t rtBRow = 0, rtBGen = 0;
  {
    XnRaPlacedKey ka = {.va = M_BASE + 5 * MEM_PAGE, .bytes = MEM_PAGE, .width = 128, .height = 128, .format = 28, .depth = 1, .mips = 1, .dim = 3, .samples = 1};
    XnRaPlacedKey kb = ka; kb.va = M_BASE + 6 * MEM_PAGE;
    uint64_t raA = 0, raB = 0;
    if (xn_ra_create_texture(ra, &ka, 1, 0, 0, fx, 8, &out) != XN_RA_OK) return 1;
    raA = out.tex_id; xn_ra_out_free(&out);
    xn_ra_set_user_data(ra, raA, idRtA, 0);
    if (xn_ra_pin_target(ra, raA) != XN_RA_OK) return 1;
    if (xn_ra_bind_view_row(ra, raA, &vd, 0, 0, 0, fx, 8, &out) != XN_RA_OK) return 1;
    xn_ra_out_free(&out);

    if (xn_ra_create_texture(ra, &kb, 1, 0, 0, fx, 8, &out) != XN_RA_OK) return 1;
    raB = out.tex_id; xn_ra_out_free(&out);
    xn_ra_set_user_data(ra, raB, idRtB, 0);
    if (xn_ra_pin_target(ra, raB) != XN_RA_OK) return 1;
    if (xn_ra_bind_view_row(ra, raB, &vd, 0, 0, 0, fx, 8, &out) != XN_RA_OK) return 1;
    rtBRow = out.row_id; rtBGen = out.row_gen;
    xn_ra_out_free(&out);
  }
  // idRtA was shadowed to Stale when idRtB was added; texGpuWroteArea(idRtA) must promote Stale->Gpu & shadow idRtB->Stale.
  texGpuWroteArea(tex, idRtA, NULL, 1, 0);
  TexBreakdown tb = {0};
  texMemStats(tex, &tb);
  if (tb.stale_wr_bytes < MEM_PAGE || tb.exact_ov_phys_wr_bytes < 2 * MEM_PAGE) {
    fprintf(stderr, "FAIL: unexpected X-ray stats after aliased RT write (stale_wr=%llu ov_wr=%llu)\n",
            (unsigned long long)tb.stale_wr_bytes, (unsigned long long)tb.exact_ov_phys_wr_bytes);
    return 1;
  }
  dlog.count = 0;
  // The mapped, superseded 711 stays while its SRV row is live; without the row it goes, even with an RTV pin.
  if (texReclaimRowless(tex, 0, mock_demat_cb, &dlog) != 0 || dlog.count != 0) {
    fprintf(stderr, "FAIL: mapped SupersededStale WR 711 with live SRV row must not demat\n");
    return 1;
  }
  if (xn_ra_drop_row(ra, rtBRow, rtBGen, fx, 8, &out) != XN_RA_OK) return 1;
  xn_ra_out_free(&out);
  xn_ra_exec_row_freed(ra, rtBRow, rtBGen);
  texSetDematerialize(tex, NULL, NULL);
  uint32_t n_rt = texReclaimRowless(tex, 0, mock_demat_cb, &dlog);
  texSetDematerialize(tex, mock_demat_cb, &dlog);
  if (n_rt != 1 || dlog.count != 1 || dlog.handle[0] != 711 ||
      dlog.flags[0] != (XN_COH_DEMAT_ROWLESS | XN_COH_DEMAT_ALLOW_WRITTEN | XN_COH_DEMAT_REQUIRE_IDLE)) {
    fprintf(stderr, "FAIL: expected rowless aliased SupersededStale WR 711 with target_pin to demat (n=%u h=%u fl=%d)\n",
            n_rt, dlog.count ? dlog.handle[0] : 0u, dlog.count ? dlog.flags[0] : -1);
    return 1;
  }
  texMemStats(tex, &tb);
  if (tb.gpu_lost_textures < 1 || tb.gpu_lost_bytes < MEM_PAGE) {
    fprintf(stderr, "FAIL: gpu_lost X-ray stats should reflect dematerialized RT 711\n");
    return 1;
  }
  // Writing back to dematerialized idRtB must clear gpu_lost and shadow idRtA to Stale.
  texGpuWroteArea(tex, idRtB, NULL, 1, 0);
  texMemStats(tex, &tb);
  if (tb.stale_wr_bytes < MEM_PAGE) {
    fprintf(stderr, "FAIL: texGpuWrote on dematerialized RT 711 must shadow RT 710 to Stale\n");
    return 1;
  }

  texRemove(tex, idLive, 1);
  texRemove(tex, idUro, 1);
  texRemove(tex, idUwr, 1);
  texRemove(tex, idSro, 1);
  texRemove(tex, idOver, 1);
  texRemove(tex, idRtA, 1);
  texRemove(tex, idRtB, 1);
  texDestroy(tex);
  pthread_mutex_destroy(&g_mem.mu);
  return 0;
}

// texRemove() takes a texture's waiting jobs out of t->mapped and t->out at once
typedef struct {
  uint32_t count;
  uint32_t handles[16];
} GoneLog;
static void on_d11_gone(void *ctx, uint32_t handle, uint32_t stencil, uint64_t after_ticket) {
  (void)stencil; (void)after_ticket;
  GoneLog *g = (GoneLog *)ctx;
  if (g->count < 16) g->handles[g->count++] = handle;
}
static uint64_t on_d11_run_ticket5(void *ctx, const TexJob *jobs, uint32_t n) {
  (void)ctx; (void)jobs; (void)n;
  return 5ull;
}

typedef struct {
  Tex *tex;
  TexId id;
  _Atomic int in_emit;
  _Atomic int emit_started;
  _Atomic int emit_done;
  _Atomic int gone_while_emitting;
  _Atomic int gone_count;
} EmitRaceCtx;

static void on_emit_race_cb(void *ctx, const GpuConvertJob *jobs, uint32_t n) {
  (void)jobs; (void)n;
  EmitRaceCtx *r = (EmitRaceCtx *)ctx;
  atomic_store_explicit(&r->in_emit, 1, memory_order_release);
  atomic_store_explicit(&r->emit_started, 1, memory_order_release);
  usleep(10000); // 10ms window for concurrent texRemove() to attempt gone_fn
  atomic_store_explicit(&r->in_emit, 0, memory_order_release);
  atomic_store_explicit(&r->emit_done, 1, memory_order_release);
}
static void on_emit_race_gone(void *ctx, uint32_t handle, uint32_t stencil, uint64_t after_ticket) {
  (void)handle; (void)stencil; (void)after_ticket;
  EmitRaceCtx *r = (EmitRaceCtx *)ctx;
  if (atomic_load_explicit(&r->in_emit, memory_order_acquire)) {
    atomic_fetch_add_explicit(&r->gone_while_emitting, 1, memory_order_acq_rel);
  }
  atomic_fetch_add_explicit(&r->gone_count, 1, memory_order_acq_rel);
}
static void *emit_race_remover(void *raw) {
  EmitRaceCtx *r = (EmitRaceCtx *)raw;
  while (!atomic_load_explicit(&r->emit_started, memory_order_acquire)) usleep(100);
  texRemove(r->tex, r->id, 0);
  return NULL;
}

static int run_d11_tex_remove_purge_unit_tests(void) {
  memset(&g_mem, 0, sizeof g_mem);
  pthread_mutex_init(&g_mem.mu, NULL);
  for (uint32_t i = 0; i < M_NPAGES; i++) atomic_store(&g_mem.gpu_page[i], MEM_NONE);

  Tex *tex = texCreate(&g_mem);
  if (!tex) return 1;
  GoneLog glog = {0};
  texSetGone(tex, on_d11_gone, &glog);

  // Remove a texture while mapped jobs are waiting for delivery.
  TexDesc td = {.format = 28, .dimension = 2, .width = 128, .height = 128, .depth = 1, .levels = 1, .slices = 2, .samples = 1, .mode = 0};
  TexId idA = 0, idB = 0;
  if (texAdd(tex, &td, M_BASE + 0 * MEM_PAGE, 801, 0, 0, &idA) != TEX_OK) return 1;
  if (texAdd(tex, &td, M_BASE + 2 * MEM_PAGE, 802, 0, 0, &idB) != TEX_OK) return 1;

  uint32_t pages[4] = {0, 1, 2, 3};
  for (uint32_t i = 0; i < 4; i++) atomic_store(&g_mem.gpu_page[i], pages[i]);
  TexJob one[1], rest[64];
  uint32_t n1 = texMapped(tex, M_BASE, pages, 4, one, 1);
  if (n1 < 4) {
    fprintf(stderr, "FAIL D11 texRemove mapped: expected overflow >=4 jobs, got %u\n", n1);
    texDestroy(tex); pthread_mutex_destroy(&g_mem.mu); return 1;
  }
  // Remove idA while its remaining slice job(s) sit in t->mapped.
  texRemove(tex, idA, 0);
  if (glog.count != 1 || glog.handles[0] != 801) {
    fprintf(stderr, "FAIL D11 texRemove mapped: expected gone(801), got count=%u h=%u\n", glog.count, glog.count ? glog.handles[0] : 0u);
    texDestroy(tex); pthread_mutex_destroy(&g_mem.mu); return 1;
  }
  uint32_t n2 = texMapped(tex, M_BASE, pages, 4, rest, 64);
  uint32_t cnt = n2 > 64 ? 64 : n2;
  uint32_t sawA = 0, sawB = 0;
  for (uint32_t k = 0; k < cnt; k++) {
    if (rest[k].texture == 801) sawA++;
    if (rest[k].texture == 802) sawB++;
  }
  if (sawA != 0 || sawB < 2) {
    fprintf(stderr, "FAIL D11 texRemove mapped: leaked or dropped live jobs (sawA=%u sawB=%u n1=%u n2=%u)\n", sawA, sawB, n1, n2);
    texDestroy(tex); pthread_mutex_destroy(&g_mem.mu); return 1;
  }
  texRemove(tex, idB, 0);

  // Repeat with jobs waiting in the output queue.
  TexId idC = 0, idD = 0;
  if (texAdd(tex, &td, M_BASE + 0 * MEM_PAGE, 803, 0, 0, &idC) != TEX_OK) return 1;
  if (texAdd(tex, &td, M_BASE + 2 * MEM_PAGE, 804, 0, 0, &idD) != TEX_OK) return 1;
  uint32_t s1 = texSync(tex, one, 1);
  if (s1 < 4) {
    fprintf(stderr, "FAIL D11 texRemove out: expected texSync overflow >=4 jobs, got %u\n", s1);
    texDestroy(tex); pthread_mutex_destroy(&g_mem.mu); return 1;
  }
  texRemove(tex, idC, 0);
  uint32_t s2 = texSync(tex, rest, 64);
  texHanded(tex);
  uint32_t scnt = s2 > 64 ? 64 : s2;
  uint32_t sawC = 0, sawD = 0;
  for (uint32_t k = 0; k < scnt; k++) {
    if (rest[k].texture == 803) sawC++;
    if (rest[k].texture == 804) sawD++;
  }
  if (sawC != 0 || sawD < 2) {
    fprintf(stderr, "FAIL D11 texRemove out: leaked or dropped live jobs (sawC=%u sawD=%u s1=%u s2=%u)\n", sawC, sawD, s1, s2);
    texDestroy(tex); pthread_mutex_destroy(&g_mem.mu); return 1;
  }
  texRemove(tex, idD, 0);

  // 3. A writable texture read back, diff_merge -> texSync too full, and texEnded in ticket order.
  texSetRun(tex, on_d11_run_ticket5, NULL);
  TexId idE = 0;
  if (texAdd(tex, &td, M_BASE + 0 * MEM_PAGE, 805, 0, 1 /* writable */, &idE) != TEX_OK) return 1;
  (void)texSync(tex, rest, 64);
  texHanded(tex);
  texGpuWroteArea(tex, idE, NULL, 1, 0);
  // CPU writes fault on pages 0 and 1: the readback completes at once and takes snapshots; changed guest bytes in both pages make diff_merge emit >=2
  // jobs at texSync.
  (void)g_mem.touch(g_mem.touch_ctx, 0, 0, MEM_W);
  (void)g_mem.touch(g_mem.touch_ctx, 1, 0, MEM_W);
  g_mem.bytes[0] ^= 0x5Au;
  g_mem.bytes[MEM_PAGE] ^= 0xA5u;
  uint32_t e1 = texSync(tex, one, 1);
  if (e1 < 2) {
    fprintf(stderr, "FAIL D11 C8 diff_merge texSync overflow: expected >=2 jobs, got %u\n", e1);
    texDestroy(tex); pthread_mutex_destroy(&g_mem.mu); return 1;
  }
  // idE goes and its VA range retires (parts 1..3 were still dirty on the GPU): all its waiting jobs go at once (poE becomes 0).
  texRemove(tex, idE, 0);
  texRetire(tex, M_BASE, 2 * MEM_PAGE);
  uint32_t s_rem = texSync(tex, rest, 64);
  texHanded(tex);
  uint32_t e2 = texEnded(tex, 5, rest, 64);
  uint32_t e3 = texEnded(tex, 6, rest, 64);
  if (s_rem != 0 || e2 != 0 || e3 != 0) {
    fprintf(stderr, "FAIL D11 C8 continuation: expected s_rem=0 e2=0 e3=0, got %u %u %u\n", s_rem, e2, e3);
    texDestroy(tex); pthread_mutex_destroy(&g_mem.mu); return 1;
  }
  texSetRun(tex, NULL, NULL);

  // 4. texSyncOneMipsCause() emits while texRemove() runs: gone_fn must wait until the emitting has ended.
  EmitRaceCtx rctx;
  memset(&rctx, 0, sizeof rctx);
  rctx.tex = tex;
  texSetGone(tex, on_emit_race_gone, &rctx);
  if (texAdd(tex, &td, M_BASE + 0 * MEM_PAGE, 806, 0, 0, &rctx.id) != TEX_OK) return 1;
  pthread_t rem_th;
  if (pthread_create(&rem_th, NULL, emit_race_remover, &rctx) != 0) return 1;
  uint32_t so = texSyncOneMipsCause(tex, rctx.id, UINT32_MAX, TEX_REVIVE_OTHER, on_emit_race_cb, &rctx);
  pthread_join(rem_th, NULL);
  if (so < 1 || atomic_load(&rctx.emit_done) != 1 || atomic_load(&rctx.gone_count) != 1 ||
      atomic_load(&rctx.gone_while_emitting) != 0) {
    fprintf(stderr, "FAIL D11 B3/C9 emit-vs-gone: so=%u emit_done=%d gone=%d raced=%d\n",
            so, atomic_load(&rctx.emit_done), atomic_load(&rctx.gone_count), atomic_load(&rctx.gone_while_emitting));
    texDestroy(tex); pthread_mutex_destroy(&g_mem.mu); return 1;
  }

  texDestroy(tex);
  pthread_mutex_destroy(&g_mem.mu);
  return 0;
}

// texAll() / texTexel() and the coherence core agree on the bytes used by thin mip tails and by several modes. texJobsRange: a twin's convert jobs
// over a guest range.
static int reg_jobs_equal(const GpuConvertJob *a, uint32_t na, const GpuConvertJob *b, uint32_t nb) {
  return na == nb && (!na || memcmp(a, b, (size_t)na * sizeof *a) == 0);
}
static int run_jobs_range_unit_tests(void) {
#define REG_FAIL(...) do { fprintf(stderr, "FAIL jobs-range: " __VA_ARGS__); fputc('\n', stderr); return 1; } while (0)
  TexDesc td = {.format = 28, .dimension = 2, .width = 256, .height = 128,
                .depth = 1, .levels = 1, .slices = 1, .samples = 1, .mode = 0};
  const uint64_t va_a = M_BASE, va_b = M_BASE + 2 * MEM_PAGE;
  GpuConvertJob init[64], want[64], got[64];
  uint32_t ninit = 0, nwant = 0;
  {
    memset(&g_mem, 0, sizeof g_mem);
    pthread_mutex_init(&g_mem.mu, NULL);
    for (uint32_t i = 0; i < M_NPAGES; i++) atomic_store_explicit(&g_mem.gpu_page[i], i, memory_order_relaxed);
    Tex *tex = texCreate(&g_mem);
    TexId a = 0, b = 0;
    if (texAdd(tex, &td, va_a, 1, 0, 0, &a) != TEX_OK || texAdd(tex, &td, va_b, 2, 0, 1, &b) != TEX_OK) REG_FAIL("add");
    ninit = texSync(tex, init, 64);
    texHanded(tex);
    if (!g_mem.marks || !ninit) REG_FAIL("marked %llu, init jobs %u (want both > 0)", (unsigned long long)g_mem.marks, ninit);
    // texJobsRange over all of twin A == A's first upload (the same emit_jobs underneath)
    TexLayout lay; char why[96];
    if (texLayout(&td, &lay, why) != TEX_OK) REG_FAIL("layout");
    nwant = texJobsRange(tex, a, va_a, va_a + lay.bytes, 0, want, 64);
    uint32_t na_init = 0;
    GpuConvertJob a_init[64];
    for (uint32_t i = 0; i < ninit; i++) if (init[i].texture == 1) a_init[na_init++] = init[i];
    if (!nwant || !reg_jobs_equal(want, nwant, a_init, na_init)) REG_FAIL("texJobsRange(A whole) %u jobs != old init %u", nwant, na_init);
    // the same jobs again, clipped ranges, direction, unknown ids
    uint32_t n = texJobsRange(tex, a, va_a, va_a + 2 * MEM_PAGE, 0, got, 64);
    if (!reg_jobs_equal(got, n, want, nwant)) REG_FAIL("texJobsRange(A whole) differs the second time (%u vs %u)", n, nwant);
    n = texJobsRange(tex, a, va_a - MEM_PAGE, va_a + 4 * MEM_PAGE, 1, got, 64);
    if (n != nwant) REG_FAIL("texJobsRange clipped to the twin: %u jobs", n);
    for (uint32_t i = 0; i < n; i++) if (!got[i].to_title) REG_FAIL("to_title not set");
    n = texJobsRange(tex, a, va_a + 256, va_a + 512, 0, got, 64);
    if (!n) REG_FAIL("texJobsRange(256 B) empty");
    for (uint32_t i = 0; i < n; i++)
      if (got[i].va >= va_a + 512 || got[i].va + got[i].bytes <= va_a + 256 || got[i].bytes > 2 * MEM_PAGE) REG_FAIL("texJobsRange(256 B) job %u out of range", i);
    if (texJobsRange(tex, a, va_b, va_b + 256, 0, got, 64) || texJobsRange(tex, 999, va_a, va_a + 256, 0, got, 64) ||
        texJobsRange(tex, a, va_a + 512, va_a + 256, 0, got, 64))
      REG_FAIL("texJobsRange outside the twin / unknown id / empty range returned jobs");
    if (texJobsRange(tex, a, va_a, va_a + 2 * MEM_PAGE, 0, NULL, 0) != nwant) REG_FAIL("texJobsRange count-only");
    texDestroy(tex);
  }
  fprintf(stderr, "test_memtex_model jobs range: PASS (init jobs %u)\n", ninit);
  return 0;
#undef REG_FAIL
}

// texRemapExport: before a remap of guest pages, the twin -> guest export jobs of every PrivateTwin part whose
// newest bytes are only on the GPU (chunked: the total count, the first min(total, max) written; the same call again
// hands out the rest). Run against the old page, they put the GPU-written texels into guest memory.
static int run_remap_export_unit_test(void) {
#define RX_FAIL(...) do { fprintf(stderr, "FAIL remap-export: " __VA_ARGS__); fputc('\n', stderr); return 1; } while (0)
  memset(&g_mem, 0, sizeof g_mem);
  pthread_mutex_init(&g_mem.mu, NULL);
  for (uint32_t i = 0; i < M_NPAGES; i++) atomic_store_explicit(&g_mem.gpu_page[i], i, memory_order_relaxed);
  static Harness rh;
  memset(&rh, 0, sizeof rh);
  rh.tex = texCreate(&g_mem);
  texSetExplicitWrite(rh.tex, 1);
  texSetRun(rh.tex, on_run_back, &rh);
  texSetGone(rh.tex, on_gone, &rh);
  // A (GPU-written) at page 1, B (never GPU-written) at page 3: 128x128 RGBA8 linear = one 64 KiB page each; writable
  // with defined contents (2), so the sync leaves both Both (writable 1 would start Gpu).
  TexDesc td = {.format = 28, .dimension = 2, .width = 128, .height = 128, .depth = 1, .levels = 1, .slices = 1,
                .samples = 1, .mode = 0};
  const uint64_t va_a = M_BASE + 1 * MEM_PAGE, va_b = M_BASE + 3 * MEM_PAGE;
  TexId ids[2] = {0, 0};
  for (int k = 0; k < 2; k++) {
    Twin *tw = &rh.twins[k];
    tw->in_use = 1; tw->handle = 901u + (uint32_t)k; tw->va = k ? va_b : va_a; tw->desc = td; tw->bpp = 4;
    if (texLayout(&td, &tw->layout, NULL) != TEX_OK || tw->layout.bytes != MEM_PAGE) RX_FAIL("layout");
    tw->twin = calloc(1, (size_t)td.width * td.height * 4u);
    if (!tw->twin || texAdd(rh.tex, &td, tw->va, tw->handle, 0, 2, &ids[k]) != TEX_OK) RX_FAIL("add %d", k);
    tw->id = ids[k];
  }
  sync_and_run(&rh);
  Twin *ta = &rh.twins[0];
  for (uint32_t i = 0; i < td.width * td.height; i++) { uint32_t v = 0xA5000000u ^ (i * 2654435761u); memcpy(ta->twin + i * 4u, &v, 4); }
  texGpuWroteArea(rh.tex, ids[0], NULL, 3, 0);   // the ticket's end mark: page 1's four parts are Gpu
  const uint8_t *ga = g_mem.bytes + (va_a - M_BASE);
  if (!memcmp(ga, ta->twin, MEM_PAGE)) RX_FAIL("guest already holds the twin (no discrimination)");
  GpuConvertJob jobs[64];
  uint32_t same = 1, newpg = 6;
  if (texRemapExport(rh.tex, va_a, &same, 1, jobs, 64)) RX_FAIL("a remap to the same page exported");
  if (texRemapExport(rh.tex, va_b, &newpg, 1, jobs, 64)) RX_FAIL("a never-GPU-written storage exported");
  TexConvStats cs0;
  texConvStats(rh.tex, &cs0);
  const uint32_t total = texRemapExport(rh.tex, va_a, &newpg, 1, jobs, 1);
  if (!total || total > 64) RX_FAIL("GPU-written storage: %u export jobs", total);
  uint32_t got = 1;
  if (total > 1) {
    const uint32_t rest = texRemapExport(rh.tex, va_a, &newpg, 1, jobs + 1, 63);
    if (rest != total - 1) RX_FAIL("chunked: first call %u, second %u (want %u)", total, rest, total - 1);
    got = total;
  }
  {   // fully handed out: the same call collects afresh (no state changed: the parts stay Gpu until the page edit)
    GpuConvertJob again[64];
    const uint32_t n2 = texRemapExport(rh.tex, va_a, &newpg, 1, again, 64);
    if (n2 != total || memcmp(again, jobs, (size_t)total * sizeof *jobs)) RX_FAIL("re-collect: %u jobs (want the same %u)", n2, total);
  }
  for (uint32_t k = 0; k < got; k++) {
    if (!jobs[k].to_title || jobs[k].texture != ta->handle || jobs[k].va < va_a || jobs[k].va + jobs[k].bytes > va_a + MEM_PAGE)
      RX_FAIL("job %u: to_title %u texture %u va 0x%llx bytes %llu", k, jobs[k].to_title, jobs[k].texture,
              (unsigned long long)jobs[k].va, (unsigned long long)jobs[k].bytes);
    exec_convert_job(&rh, &jobs[k]);
  }
  if (memcmp(ga, ta->twin, MEM_PAGE)) RX_FAIL("the export jobs did not put the GPU-written texels into the old page");
  TexConvStats cs1;
  texConvStats(rh.tex, &cs1);
  if (cs1.pt[XN_COH_PT_REMAP_EXPORTS] < cs0.pt[XN_COH_PT_REMAP_EXPORTS] + 4u)
    RX_FAIL("PT_REMAP_EXPORTS %llu -> %llu (want +4 parts)", (unsigned long long)cs0.pt[XN_COH_PT_REMAP_EXPORTS],
            (unsigned long long)cs1.pt[XN_COH_PT_REMAP_EXPORTS]);
  texRemove(rh.tex, ids[0], rh.ticket);
  texRemove(rh.tex, ids[1], rh.ticket);
  texDestroy(rh.tex);
  pthread_mutex_destroy(&g_mem.mu);
  for (int k = 0; k < MAX_TWINS; k++) if (rh.twins[k].in_use) free(rh.twins[k].twin);
  fprintf(stderr, "test_memtex_model remap-export: PASS (%u jobs, chunked 1 + %u; same-page / never-written: 0)\n", total, total - 1);
  return 0;
#undef RX_FAIL
}

int main(int argc, char **argv) {
  int neg = 0, no_remove = 0, explicit_w = 0, race = 0, nseeds = 100, steps = 120, verbose = 1;
  int from = 1;
  int async = 0, a_seeds = 200, a_steps = 300, a_from = 1;
  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "--neg") == 0) neg = 1;
    else if (strcmp(argv[i], "--no-remove") == 0) no_remove = 1;
    else if (strcmp(argv[i], "--explicit") == 0) explicit_w = 1;
    else if (strcmp(argv[i], "--race") == 0) race = 1;
    else if (strcmp(argv[i], "--seeds") == 0 && i + 1 < argc) nseeds = atoi(argv[++i]);
    else if (strcmp(argv[i], "--from") == 0 && i + 1 < argc) from = atoi(argv[++i]);
    else if (strcmp(argv[i], "--steps") == 0 && i + 1 < argc) steps = atoi(argv[++i]);
    else if (strcmp(argv[i], "--quiet") == 0) verbose = 0;
    else if (strcmp(argv[i], "--neg-no-sync-one") == 0) g_neg_no_sync_one = 1;
    else if (strcmp(argv[i], "--trace") == 0) verbose = 2;
    else if (strcmp(argv[i], "--async") == 0 || strcmp(argv[i], "--inline") == 0) async = 1;
    else if (strcmp(argv[i], "--landed") == 0 || strcmp(argv[i], "--rowless") == 0) {
      fprintf(stderr, "test_memtex_model: %s was removed with the in-stream write-back; use --async\n", argv[i]);
      return 2;
    }
    else if (strcmp(argv[i], "--coalesce") == 0) g_coalesce = 3u;   // XN_COH_WIDEN_BOTH | XN_COH_WIDEN_LEVEL
    else if ((strcmp(argv[i], "--async-seeds") == 0 || strcmp(argv[i], "--inline-seeds") == 0) && i + 1 < argc) a_seeds = atoi(argv[++i]);
    else if ((strcmp(argv[i], "--async-steps") == 0 || strcmp(argv[i], "--inline-steps") == 0) && i + 1 < argc) a_steps = atoi(argv[++i]);
    else if ((strcmp(argv[i], "--async-from") == 0 || strcmp(argv[i], "--inline-from") == 0) && i + 1 < argc) a_from = atoi(argv[++i]);
  }
  if (race) return run_race_test(nseeds > 0 ? nseeds : 2000);
  if (async) {   // The async-ticket model (all-HW, then scoped readbacks), then its negative controls
    int failed = 0;
    uint64_t fr = 0, fw = 0;
    memset(&g_async_tot, 0, sizeof g_async_tot);
    for (int lane = 1; lane <= 3; lane += 2)
      for (int s = a_from; s < a_from + a_seeds; s++)
        if (run_seed_ex((uint64_t)s, a_steps, 0, no_remove, 1, failed < 3 ? verbose : 0, &fr, &fw, lane)) failed++;
    const AsyncStats *t = &g_async_tot;
    printf("test_memtex_model --async: %d/%d seeds failed (steps=%d, all-HW + scoped) enq=%llu landed=%llu tag1=%llu "
           "tag3=%llu uploads=%llu guard_waits=%llu alias_waits=%llu nbr_r=%llu nbr_w=%llu rb_all=%llu rb_all_waited=%llu rb_scoped=%llu "
           "rb_scoped_left=%llu rb_fallback=%llu pt_merged=%llu pt_nosnap=%llu pt_synced=%llu\n",
           failed, 2 * a_seeds, a_steps, (unsigned long long)t->enq, (unsigned long long)t->landed,
           (unsigned long long)t->tag1, (unsigned long long)t->tag3, (unsigned long long)t->up_jobs,
           (unsigned long long)t->guard_waits, (unsigned long long)t->alias_waits, (unsigned long long)t->nbr_reads, (unsigned long long)t->nbr_writes,
           (unsigned long long)t->rb_all, (unsigned long long)t->rb_all_waited, (unsigned long long)t->rb_scoped,
           (unsigned long long)t->rb_scoped_left, (unsigned long long)t->rb_fallback,
           (unsigned long long)t->pt[XN_COH_PT_CPU_MARK_MERGED], (unsigned long long)t->pt[XN_COH_PT_CPU_MARK_NOSNAP],
           (unsigned long long)t->pt[XN_COH_PT_CPU_MARK_SYNCED]);
    // Coverage the soundness claim rests on: both marks, uploads riding a ticket, guarded and neighbour accesses, an
    // all-HW readback that waited a pending ticket, a scoped one that left one in flight, and a tag-3 end mark merged
    // into a Cpu part (a neighbour store while its ticket was in flight).
    const int covered = t->tag1 > 0 && t->tag3 > 0 && t->up_jobs > 0 && t->guard_waits > 0 && t->nbr_reads > 0 &&
                        t->nbr_writes > 0 && t->rb_all_waited > 0 && t->rb_scoped > 0 && t->rb_scoped_left > 0 &&
                        t->pt[XN_COH_PT_CPU_MARK_MERGED] > 0;
    if (!covered) printf("test_memtex_model --async: FAIL (coverage: a mark / upload / guard / readback path never ran)\n");
    // NEG: the readback waits no pending ticket; the scoped lane waits arrival < epoch (one short); no tag-3 end mark.
    static const struct { int am; const char *name; } negs[] = {
      {1 | 4, "readback-nowait"}, {3 | 8, "scope-off-by-one"}, {1 | 16, "drop-tag3-end-mark"},
    };
    int neg_ok = 1;
    for (size_t k = 0; k < sizeof negs / sizeof negs[0]; k++) {
      int nf = 0, first = 0;
      for (int s = a_from; s < a_from + a_seeds && !nf; s++)
        if (run_seed_ex((uint64_t)s, a_steps, 0, no_remove, 1, 0, &fr, &fw, negs[k].am)) { nf++; first = s; }
      printf("test_memtex_model --async NEG %s: %s (first failing seed %d)\n", negs[k].name, nf ? "CAUGHT" : "NOT CAUGHT", first);
      if (!nf) neg_ok = 0;
    }
    return (failed == 0 && covered && neg_ok) ? 0 : 1;
  }
  if (!neg && run_fastpath_unit_tests() != 0) return 1;
  if (!neg && run_row_safe_demat_unit_tests() != 0) return 1;
  if (!neg && run_d11_tex_remove_purge_unit_tests() != 0) return 1;
  if (!neg && run_jobs_range_unit_tests() != 0) return 1;
  if (!neg && run_remap_export_unit_test() != 0) return 1;
  int failed = 0;
  uint64_t fr = 0, fw = 0;
  for (int s = from; s < from + nseeds; s++) {
    int r = run_seed((uint64_t)s, steps, neg, no_remove, explicit_w, failed < 5 ? verbose : 0, &fr, &fw);
    if (r) failed++;
  }
  printf("test_memtex_model%s%s%s%s: %d/%d seeds failed (steps=%d, fault_r=%llu, fault_w=%llu)\n",
         explicit_w ? " --explicit" : "", neg ? " --neg" : "", g_neg_no_sync_one ? " --neg-no-sync-one" : "", g_coalesce ? " --coalesce" : "", failed, nseeds, steps,
         (unsigned long long)fr, (unsigned long long)fw);
  if (g_coalesce) {
    printf("test_memtex_model --coalesce: widen merges=%llu level_promotions=%llu widened_jobs=%llu\n",
           (unsigned long long)g_widen[0], (unsigned long long)g_widen[1], (unsigned long long)g_widen[2]);
    if (!neg && g_widen[0] + g_widen[1] == 0) { printf("test_memtex_model --coalesce: FAIL (coverage: nothing widened)\n"); return 1; }
  }
  if (neg || g_neg_no_sync_one) return failed > 0 ? 0 : 1; // neg must fail.
  return failed == 0 ? 0 : 1;
}
