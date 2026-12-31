// exec_rt_alias.h: render targets that share guest memory share a Metal placement heap too (XNATIVE_RT_ALIAS_SHARE, off by default). Pure
// C11, shared by exec_metal.m and tests/unit/test_rt_alias.c.
// - The console's frame graph maps multiple guest VAs (or multiple placed resources inside a D3D12 heap) onto the same physical 64 KiB
//   pages. Without aliasing, each placed target allocates its own private MTLTexture, 2 to 4 times the memory.
// - memPhysRuns() gives the exact physical byte runs [lo, hi) (lo = (phys_page << 16) | page_off) at creation time. Two textures alias
//   iff their runs share at least `share_pct`% of the smaller texture's bytes (default 50%; 0 = any overlap). Gaps between disjoint pages
//   are never merged, so targets that do not alias are never taken to.
// - Aliased textures with the same compat_class (storage/hazard/compression modes) pack into a shared MTLHeapTypePlacement (private,
//   untracked): an offset `at` is legal iff `at % align == 0`, `at + size <= heap_size`, and every slot (live or unretired tombstone)
//   overlapping `[at, at + size)` aliases it.
// - Freed slots stay as tombstones until the GPU passes `retire_ticket`, so non-aliasing textures never reuse memory whose GPU work may
//   still be in flight. When a heap's live_count and tombstones both reach 0, the backend frees the MTLHeap.
#ifndef XNATIVE_EXEC_RT_ALIAS_H
#define XNATIVE_EXEC_RT_ALIAS_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define XN_RT_ALIAS_NO_FIT   UINT64_MAX
#define XN_RT_ALIAS_HEAP_MIN_ALIGN 65536ull
#define XN_RT_ALIAS_MAX_RUNS 1024u

// Fallback / rejection reasons tracked in telemetry.
enum {
  XN_RTA_FB_DISABLED = 0u,
  XN_RTA_FB_INELIGIBLE,
  XN_RTA_FB_TOO_SMALL,
  XN_RTA_FB_UNBACKED,
  XN_RTA_FB_RUNS_OVERFLOW,
  XN_RTA_FB_HEAP_ALLOC_FAIL,
  XN_RTA_FB_TEX_ALLOC_FAIL,
  XN_RTA_FB_OVERFLOW,
  XN_RTA_FB_UPGRADE,
  XN_RTA_FB_COUNT
};

typedef struct {
  int enabled;          // XNATIVE_RT_ALIAS_SHARE (default 0)
  uint64_t min_bytes;   // 1 MiB; smaller RTs stay standalone
  uint32_t share_pct;   // 50; 0 = any >0 overlap
} XnRtAliasConfig;

typedef struct {
  uint64_t lo; // (phys_page << 16) | page_offset
  uint64_t hi; // exclusive physical byte end
} XnRtAliasRun;

typedef struct {
  uint64_t va;
  uint64_t guest_bytes;
  uint64_t metal_size;
  uint64_t metal_align;
  uint32_t width, height, depth, levels, slices, samples;
  uint32_t format, type, usage;
  uint32_t d3d_flags;    // D3D12_RESOURCE_FLAGS (1=RTV, 2=DSV, 4=UAV)
  uint32_t compat_class; // storageMode | hazardTrackingMode | compressionMode key
  uint8_t is_depth;
  uint8_t is_shared_lin;
} XnRtAliasTexInfo;

// Reference to a shared heap, readable without a lock, shared by XnRtAliasHeap and live ExecRtAliasLeases. `nslots` mirrors h->nslots
// (live slots + unretired tombstones). With nslots <= 1 no other texture overlaps, live or in flight: no ResourceAlias needed.
typedef struct {
  uint32_t nslots; // atomic (release/acquire): live_count + unretired tombstones
  uint32_t refs;   // atomic (acq_rel): 1 owned by XnRtAliasHeap + 1 per retained external lease
} XnRtAliasHeapRef;

static inline XnRtAliasHeapRef *xnRtAliasHeapRefCreate_(uint32_t init_nslots) {
  XnRtAliasHeapRef *r = (XnRtAliasHeapRef *)calloc(1, sizeof *r);
  if (!r) return NULL;
  __atomic_store_n(&r->nslots, init_nslots, __ATOMIC_RELAXED);
  __atomic_store_n(&r->refs, 1u, __ATOMIC_RELAXED);
  return r;
}

static inline void xnRtAliasHeapRefRetain(XnRtAliasHeapRef *r) {
  if (r) __atomic_fetch_add(&r->refs, 1u, __ATOMIC_RELAXED);
}

static inline void xnRtAliasHeapRefRelease(XnRtAliasHeapRef *r) {
  if (!r) return;
  if (__atomic_sub_fetch(&r->refs, 1u, __ATOMIC_ACQ_REL) == 0u) free(r);
}

static inline void xnRtAliasHeapRefSetSlots_(XnRtAliasHeapRef *r, uint32_t nslots) {
  if (r) __atomic_store_n(&r->nslots, nslots, __ATOMIC_RELEASE);
}

static inline int xnRtAliasHeapRefIsShared(const XnRtAliasHeapRef *r) {
  return (r && __atomic_load_n(&r->nslots, __ATOMIC_ACQUIRE) > 1u) ? 1 : 0;
}

typedef struct {
  uint64_t heap_id;
  uint32_t slot_id;
  void *mtl_heap;
  XnRtAliasHeapRef *heap_ref; // borrowed from XnRtAliasHeap; caller retains under pool lock if stored
  uint64_t offset;
  uint64_t size;
  uint64_t heap_size;
  uint8_t reused_heap;   // 1 = packed into existing alias heap, 0 = created new heap
  uint8_t overlaps_old;  // 1 = upgrade slot overlaps old slot in same heap (only valid when !needs_copy)
  uint8_t became_shared; // 1 = heap transitioned nslots 1 -> >1 on this placement
} XnRtAliasPlacement;

typedef struct {
  void *ctx;
  void *(*alloc_heap)(void *ctx, uint64_t bytes, uint32_t compat_class, uint64_t *actual_size_out);
  void  (*free_heap)(void *ctx, void *mtl_heap, uint64_t heap_size);
} XnRtAliasBackend;

typedef struct {
  uint64_t lo, hi;
  uint64_t standalone_bytes;
  uint64_t retire_ticket;
  XnRtAliasRun *runs;
  uint32_t nruns;
  uint32_t slot_id;
  uint8_t live;
} XnRtAliasSlot;

typedef struct {
  uint64_t heap_id;
  void *mtl_heap;
  XnRtAliasHeapRef *href;
  uint64_t heap_size;
  uint32_t compat_class;
  uint32_t live_count;
  uint32_t peak_live;
  uint32_t total_placed;
  uint32_t next_slot_id;
  uint64_t max_retire_ticket;
  XnRtAliasSlot *slots;
  uint32_t nslots, cap_slots;
  uint8_t dead;
} XnRtAliasHeap;

typedef struct {
  uint64_t candidates;
  uint64_t placed_total;
  uint64_t placed_reused;
  uint64_t live_textures;
  uint64_t peak_live_textures;
  uint64_t heaps_created;
  uint64_t heaps_retired;
  uint64_t live_heaps;
  uint64_t shared_heaps; // live heaps currently having nslots > 1 (live + unretired tombstones)
  uint64_t peak_live_heaps;
  uint64_t live_standalone_bytes;
  uint64_t peak_standalone_bytes;
  uint64_t live_heap_bytes;
  uint64_t peak_heap_bytes;
  uint64_t peak_saved_bytes;
  uint64_t overflow_new_heap;
  uint64_t upgrades_in_place;
  uint64_t upgrades_relocated;
  uint64_t upgrades_detached;
  uint64_t tombstones_reclaimed;
  uint64_t fallbacks[XN_RTA_FB_COUNT];
} XnRtAliasStats;

typedef struct {
  XnRtAliasConfig cfg;
  XnRtAliasBackend backend;
  XnRtAliasHeap *heaps;
  uint32_t nheaps, cap_heaps;
  uint64_t next_heap_id;
  XnRtAliasStats stats;
} XnRtAliasPool;

static inline int xnRtAliasIsPow2(uint64_t v) {
  return v != 0ull && (v & (v - 1ull)) == 0ull;
}

static inline uint64_t xnRtAliasAlignUp(uint64_t v, uint64_t a, int *overflow_out) {
  if (a <= 1ull) { if (overflow_out) *overflow_out = 0; return v; }
  uint64_t rem = v % a;
  if (!rem) { if (overflow_out) *overflow_out = 0; return v; }
  uint64_t add = a - rem;
  if (v > UINT64_MAX - add) { if (overflow_out) *overflow_out = 1; return UINT64_MAX; }
  if (overflow_out) *overflow_out = 0;
  return v + add;
}

static inline XnRtAliasConfig xnRtAliasConfigParse(const char *env_on) {
  XnRtAliasConfig cfg;
  memset(&cfg, 0, sizeof cfg);
  cfg.enabled = (env_on && env_on[0] && atoi(env_on) > 0) ? 1 : 0;
  cfg.min_bytes = 1ull << 20;
  cfg.share_pct = 50u;
  return cfg;
}

static inline XnRtAliasConfig xnRtAliasConfigFromEnv(void) {
  return xnRtAliasConfigParse(getenv("XNATIVE_RT_ALIAS_SHARE"));
}

static inline int xnRtAliasEligible(const XnRtAliasConfig *cfg, const XnRtAliasTexInfo *ti,
                                    uint32_t *out_fb_reason) {
  if (!cfg || !cfg->enabled) {
    if (out_fb_reason) *out_fb_reason = XN_RTA_FB_DISABLED;
    return 0;
  }
  if (!ti || ti->is_shared_lin || !ti->va || !ti->guest_bytes ||
      !ti->metal_size || !xnRtAliasIsPow2(ti->metal_align) ||
      ((ti->usage & 4u) == 0u && !ti->is_depth)) {
    if (out_fb_reason) *out_fb_reason = XN_RTA_FB_INELIGIBLE;
    return 0;
  }
  if (ti->metal_size < cfg->min_bytes) {
    if (out_fb_reason) *out_fb_reason = XN_RTA_FB_TOO_SMALL;
    return 0;
  }
  return 1;
}

static inline int xnRtAliasCmpRun_(const void *a, const void *b) {
  const XnRtAliasRun *x = (const XnRtAliasRun *)a;
  const XnRtAliasRun *y = (const XnRtAliasRun *)b;
  if (x->lo != y->lo) return (x->lo > y->lo) - (x->lo < y->lo);
  return (x->hi > y->hi) - (x->hi < y->hi);
}

// Sorts and coalesces only adjacent/overlapping runs; never bridges a gap.
static inline uint32_t xnRtAliasRunsNormalize(XnRtAliasRun *runs, uint32_t n) {
  if (!runs || !n) return 0u;
  // Filter empty/inverted runs first.
  uint32_t valid = 0u;
  for (uint32_t i = 0u; i < n; ++i) {
    if (runs[i].hi > runs[i].lo) runs[valid++] = runs[i];
  }
  if (valid <= 1u) return valid;
  qsort(runs, valid, sizeof runs[0], xnRtAliasCmpRun_);
  uint32_t w = 0u;
  for (uint32_t i = 0u; i < valid; ++i) {
    if (w > 0u && runs[w - 1u].hi >= runs[i].lo) {
      if (runs[i].hi > runs[w - 1u].hi) runs[w - 1u].hi = runs[i].hi;
    } else {
      runs[w++] = runs[i];
    }
  }
  return w;
}

static inline uint64_t xnRtAliasRunsBytes(const XnRtAliasRun *runs, uint32_t n) {
  uint64_t total = 0ull;
  for (uint32_t i = 0u; i < n; ++i) {
    if (runs[i].hi > runs[i].lo) total += (runs[i].hi - runs[i].lo);
  }
  return total;
}

// Exact shared physical byte count between two normalized (sorted, disjoint) run arrays.
static inline uint64_t xnRtAliasRunsOverlap(const XnRtAliasRun *a, uint32_t na,
                                            const XnRtAliasRun *b, uint32_t nb) {
  uint64_t shared = 0ull;
  uint32_t i = 0u, j = 0u;
  while (i < na && j < nb) {
    const uint64_t lo = (a[i].lo > b[j].lo) ? a[i].lo : b[j].lo;
    const uint64_t hi = (a[i].hi < b[j].hi) ? a[i].hi : b[j].hi;
    if (lo < hi) shared += (hi - lo);
    if (a[i].hi < b[j].hi) i++;
    else j++;
  }
  return shared;
}

// Returns 1 iff two normalized run arrays share >= share_pct% of the smaller span's bytes
// (or any >0 byte overlap when share_pct == 0).
static inline int xnRtAliasRunsAlias(const XnRtAliasRun *a, uint32_t na,
                                     const XnRtAliasRun *b, uint32_t nb,
                                     uint32_t share_pct) {
  const uint64_t shared = xnRtAliasRunsOverlap(a, na, b, nb);
  if (!shared) return 0;
  if (share_pct == 0u) return 1;
  const uint64_t ba = xnRtAliasRunsBytes(a, na);
  const uint64_t bb = xnRtAliasRunsBytes(b, nb);
  const uint64_t smaller = (ba < bb) ? ba : bb;
  if (!smaller) return 0;
  return ((__uint128_t)shared * 100u >= (__uint128_t)smaller * (uint64_t)share_pct) ? 1 : 0;
}

static inline int xnRtAliasCmpU64_(const void *a, const void *b) {
  const uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
  return (x > y) - (x < y);
}

// Lowest offset aligned to `align` inside [0, limit] such that [at, at + size) overlaps only slots in `slots[0..nslots-1]` (live or
// unretired tombstones) that physically alias `runs`. When `exclude_slot_id != 0`, that slot must not be overlapped even if it aliases.
// When `avoid_tombstones != 0`, no tombstone may be overlapped (GPU-copying upgrades: newTex must not overlap oldTex or a stacked
// carryCopySrc). Returns XN_RT_ALIAS_NO_FIT if nothing fits within `limit`.
static inline uint64_t xnRtAliasFitInSlotsExcluding_(const XnRtAliasSlot *slots, uint32_t nslots,
                                                     uint64_t size, uint64_t align,
                                                     const XnRtAliasRun *runs, uint32_t nruns,
                                                     uint32_t share_pct, uint64_t limit,
                                                     uint32_t exclude_slot_id, int avoid_tombstones) {
  if (!size || !xnRtAliasIsPow2(align) || size > limit) return XN_RT_ALIAS_NO_FIT;
  uint32_t stack_conf[64];
  uint64_t stack_cand[65];
  uint32_t *conf = stack_conf;
  uint64_t *cand = stack_cand;
  if (nslots > 64u) {
    conf = (uint32_t *)malloc((size_t)nslots * sizeof(uint32_t));
    cand = (uint64_t *)malloc((size_t)(nslots + 1u) * sizeof(uint64_t));
    if (!conf || !cand) {
      free(conf);
      free(cand);
      return XN_RT_ALIAS_NO_FIT;
    }
  }
  uint32_t nconf = 0u;
  uint32_t ncand = 0u;
  cand[ncand++] = 0ull;
  for (uint32_t i = 0u; i < nslots; ++i) {
    const int hard_conflict =
        (exclude_slot_id != 0u && slots[i].slot_id == exclude_slot_id) ||
        (avoid_tombstones != 0 && !slots[i].live);
    if (hard_conflict || !xnRtAliasRunsAlias(slots[i].runs, slots[i].nruns, runs, nruns, share_pct)) {
      conf[nconf++] = i;
      int ovf = 0;
      uint64_t next_at = xnRtAliasAlignUp(slots[i].hi, align, &ovf);
      if (!ovf && next_at <= limit - size) cand[ncand++] = next_at;
    }
  }
  if (ncand > 1u) qsort(cand, ncand, sizeof(uint64_t), xnRtAliasCmpU64_);
  uint64_t found = XN_RT_ALIAS_NO_FIT;
  for (uint32_t c = 0u; c < ncand; ++c) {
    if (c > 0u && cand[c] == cand[c - 1u]) continue;
    const uint64_t at = cand[c];
    if (at > limit - size) break;
    const uint64_t end = at + size;
    int ok = 1;
    for (uint32_t k = 0u; k < nconf; ++k) {
      const XnRtAliasSlot *m = &slots[conf[k]];
      if (m->lo < end && at < m->hi) { ok = 0; break; }
    }
    if (ok) { found = at; break; }
  }
  if (conf != stack_conf) free(conf);
  if (cand != stack_cand) free(cand);
  return found;
}

static inline uint64_t xnRtAliasFitInSlots(const XnRtAliasSlot *slots, uint32_t nslots,
                                           uint64_t size, uint64_t align,
                                           const XnRtAliasRun *runs, uint32_t nruns,
                                           uint32_t share_pct, uint64_t limit) {
  return xnRtAliasFitInSlotsExcluding_(slots, nslots, size, align, runs, nruns, share_pct, limit, 0u, 0);
}

static inline uint64_t xnRtAliasFitOffset(const XnRtAliasHeap *h, uint64_t size, uint64_t align,
                                          const XnRtAliasRun *runs, uint32_t nruns,
                                          uint32_t share_pct) {
  if (!h || h->dead) return XN_RT_ALIAS_NO_FIT;
  return xnRtAliasFitInSlots(h->slots, h->nslots, size, align, runs, nruns, share_pct, h->heap_size);
}

static inline void xnRtAliasPoolInit(XnRtAliasPool *p, XnRtAliasConfig cfg, XnRtAliasBackend be) {
  memset(p, 0, sizeof *p);
  p->cfg = cfg;
  p->backend = be;
  p->next_heap_id = 1ull;
}

static inline void xnRtAliasUpdatePeaks_(XnRtAliasPool *p) {
  if (p->stats.live_textures > p->stats.peak_live_textures)
    p->stats.peak_live_textures = p->stats.live_textures;
  if (p->stats.live_heaps > p->stats.peak_live_heaps)
    p->stats.peak_live_heaps = p->stats.live_heaps;
  if (p->stats.live_standalone_bytes > p->stats.peak_standalone_bytes)
    p->stats.peak_standalone_bytes = p->stats.live_standalone_bytes;
  if (p->stats.live_heap_bytes > p->stats.peak_heap_bytes)
    p->stats.peak_heap_bytes = p->stats.live_heap_bytes;
  if (p->stats.live_standalone_bytes > p->stats.live_heap_bytes) {
    uint64_t saved = p->stats.live_standalone_bytes - p->stats.live_heap_bytes;
    if (saved > p->stats.peak_saved_bytes) p->stats.peak_saved_bytes = saved;
  }
}

static inline XnRtAliasHeap *xnRtAliasFindHeap_(XnRtAliasPool *p, uint64_t heap_id) {
  if (!p || !heap_id) return NULL;
  for (uint32_t i = 0u; i < p->nheaps; ++i) {
    if (!p->heaps[i].dead && p->heaps[i].heap_id == heap_id) return &p->heaps[i];
  }
  return NULL;
}

static inline void xnRtAliasSyncHeapShared_(XnRtAliasPool *p, XnRtAliasHeap *h, uint32_t old_nslots) {
  if (!h) return;
  xnRtAliasHeapRefSetSlots_(h->href, h->nslots);
  if (p) {
    const int was_shared = (old_nslots > 1u) ? 1 : 0;
    const int now_shared = (h->nslots > 1u) ? 1 : 0;
    if (!was_shared && now_shared) p->stats.shared_heaps++;
    else if (was_shared && !now_shared && p->stats.shared_heaps > 0u) p->stats.shared_heaps--;
  }
}

static inline int xnRtAliasHeapIsShared(const XnRtAliasPool *p, uint64_t heap_id) {
  if (!p || !heap_id) return 0;
  for (uint32_t i = 0u; i < p->nheaps; ++i) {
    if (!p->heaps[i].dead && p->heaps[i].heap_id == heap_id) {
      return (p->heaps[i].nslots > 1u) ? 1 : 0;
    }
  }
  return 0;
}

// Drains tombstones whose GPU work has completed (retire_ticket <= ended_ticket) and retires
// any heap whose live_count and tombstone count both reach 0. Returns count of heaps retired.
static inline uint32_t xnRtAliasDrainRetired(XnRtAliasPool *p, uint64_t ended_ticket) {
  if (!p) return 0u;
  uint32_t retired = 0u;
  for (uint32_t hi = 0u; hi < p->nheaps; ++hi) {
    XnRtAliasHeap *h = &p->heaps[hi];
    if (h->dead) continue;
    const uint32_t old_ns = h->nslots;
    uint32_t w = 0u;
    for (uint32_t si = 0u; si < h->nslots; ++si) {
      if (!h->slots[si].live && h->slots[si].retire_ticket <= ended_ticket) {
        free(h->slots[si].runs);
        h->slots[si].runs = NULL;
        p->stats.tombstones_reclaimed++;
      } else {
        if (w != si) h->slots[w] = h->slots[si];
        w++;
      }
    }
    h->nslots = w;
    xnRtAliasSyncHeapShared_(p, h, old_ns);
    if (h->live_count == 0u && h->nslots == 0u) {
      void *raw = h->mtl_heap;
      uint64_t hsz = h->heap_size;
      XnRtAliasHeapRef *hr = h->href;
      free(h->slots);
      memset(h, 0, sizeof *h);
      h->dead = 1u;
      xnRtAliasHeapRefRelease(hr);
      if (p->stats.live_heaps > 0u) p->stats.live_heaps--;
      p->stats.live_heap_bytes = (p->stats.live_heap_bytes >= hsz) ? (p->stats.live_heap_bytes - hsz) : 0ull;
      p->stats.heaps_retired++;
      if (p->backend.free_heap && raw) p->backend.free_heap(p->backend.ctx, raw, hsz);
      retired++;
    }
  }
  return retired;
}

static inline void xnRtAliasPoolDestroy(XnRtAliasPool *p) {
  if (!p) return;
  for (uint32_t hi = 0u; hi < p->nheaps; ++hi) {
    XnRtAliasHeap *h = &p->heaps[hi];
    if (h->dead) continue;
    for (uint32_t si = 0u; si < h->nslots; ++si) {
      free(h->slots[si].runs);
    }
    free(h->slots);
    if (h->href) {
      xnRtAliasHeapRefSetSlots_(h->href, 0u);
      xnRtAliasHeapRefRelease(h->href);
      h->href = NULL;
    }
    if (p->backend.free_heap && h->mtl_heap) {
      p->backend.free_heap(p->backend.ctx, h->mtl_heap, h->heap_size);
    }
    h->dead = 1u;
  }
  free(p->heaps);
  memset(p, 0, sizeof *p);
}

static inline int xnRtAliasHeapPushSlot_(XnRtAliasHeap *h, uint64_t lo, uint64_t hi,
                                         uint64_t standalone_bytes,
                                         const XnRtAliasRun *runs, uint32_t nruns,
                                         uint32_t *out_slot_id) {
  if (h->nslots == h->cap_slots) {
    uint32_t ncap = h->cap_slots ? (h->cap_slots * 2u) : 8u;
    XnRtAliasSlot *ns = (XnRtAliasSlot *)realloc(h->slots, (size_t)ncap * sizeof *ns);
    if (!ns) return 0;
    h->slots = ns;
    h->cap_slots = ncap;
  }
  XnRtAliasRun *rcopy = (XnRtAliasRun *)malloc((size_t)nruns * sizeof *rcopy);
  if (!rcopy) return 0;
  memcpy(rcopy, runs, (size_t)nruns * sizeof *rcopy);
  uint32_t sid = ++h->next_slot_id;
  if (!sid) sid = ++h->next_slot_id;
  h->slots[h->nslots++] = (XnRtAliasSlot){
    .lo = lo, .hi = hi, .standalone_bytes = standalone_bytes,
    .retire_ticket = 0ull, .runs = rcopy, .nruns = nruns,
    .slot_id = sid, .live = 1u
  };
  h->live_count++;
  h->total_placed++;
  if (h->live_count > h->peak_live) h->peak_live = h->live_count;
  if (out_slot_id) *out_slot_id = sid;
  return 1;
}

typedef struct { uint32_t heap_idx; uint64_t shared; uint64_t heap_id; } XnRtAliasRelHeap_;
static inline int xnRtAliasCmpRelHeap_(const void *a, const void *b) {
  const XnRtAliasRelHeap_ *x = (const XnRtAliasRelHeap_ *)a;
  const XnRtAliasRelHeap_ *y = (const XnRtAliasRelHeap_ *)b;
  if (x->shared != y->shared) return (y->shared > x->shared) - (y->shared < x->shared);
  return (x->heap_id > y->heap_id) - (x->heap_id < y->heap_id);
}

// Attempts to place a texture described by `ti` and physical byte runs `raw_runs[0..raw_nruns-1]`.
// Returns 1 on placement (filling `*out`), 0 on fallback to standalone texture.
static inline int xnRtAliasPlace(XnRtAliasPool *p, const XnRtAliasTexInfo *ti,
                                 const XnRtAliasRun *raw_runs, uint32_t raw_nruns,
                                 uint64_t ended_ticket, XnRtAliasPlacement *out) {
  if (out) memset(out, 0, sizeof *out);
  if (!p || !ti || !out) return 0;
  uint32_t fb = XN_RTA_FB_INELIGIBLE;
  if (!xnRtAliasEligible(&p->cfg, ti, &fb)) {
    p->stats.fallbacks[fb]++;
    return 0;
  }
  p->stats.candidates++;
  if (!raw_runs || !raw_nruns) {
    p->stats.fallbacks[XN_RTA_FB_UNBACKED]++;
    return 0;
  }
  if (raw_nruns > XN_RT_ALIAS_MAX_RUNS) {
    p->stats.fallbacks[XN_RTA_FB_RUNS_OVERFLOW]++;
    return 0;
  }
  XnRtAliasRun norm[XN_RT_ALIAS_MAX_RUNS];
  memcpy(norm, raw_runs, (size_t)raw_nruns * sizeof norm[0]);
  const uint32_t nruns = xnRtAliasRunsNormalize(norm, raw_nruns);
  if (!nruns) {
    p->stats.fallbacks[XN_RTA_FB_UNBACKED]++;
    return 0;
  }
  // Reclaim any completed tombstones/empty heaps before fitting.
  (void)xnRtAliasDrainRetired(p, ended_ticket);

  // Pass 1: find all live compatible heaps that contain at least one physically aliased slot.
  XnRtAliasRelHeap_ rel_s[64];
  XnRtAliasRelHeap_ *rel = rel_s;
  uint32_t nrel = 0u, cap_rel = 64u;
  for (uint32_t hi = 0u; hi < p->nheaps; ++hi) {
    const XnRtAliasHeap *h = &p->heaps[hi];
    if (h->dead || h->compat_class != ti->compat_class || h->nslots == 0u) continue;
    uint64_t shared = 0ull;
    for (uint32_t si = 0u; si < h->nslots; ++si) {
      if (xnRtAliasRunsAlias(h->slots[si].runs, h->slots[si].nruns, norm, nruns, p->cfg.share_pct)) {
        shared += xnRtAliasRunsOverlap(h->slots[si].runs, h->slots[si].nruns, norm, nruns);
      }
    }
    if (!shared) continue;
    if (nrel == cap_rel) {
      uint32_t nc = cap_rel * 2u;
      XnRtAliasRelHeap_ *nr = (rel == rel_s)
                                  ? (XnRtAliasRelHeap_ *)malloc((size_t)nc * sizeof *nr)
                                  : (XnRtAliasRelHeap_ *)realloc(rel, (size_t)nc * sizeof *nr);
      if (!nr) break;
      if (rel == rel_s) memcpy(nr, rel_s, (size_t)nrel * sizeof *nr);
      rel = nr;
      cap_rel = nc;
    }
    rel[nrel++] = (XnRtAliasRelHeap_){ hi, shared, h->heap_id };
  }
  if (nrel > 1u) qsort(rel, nrel, sizeof rel[0], xnRtAliasCmpRelHeap_);
  for (uint32_t ri = 0u; ri < nrel; ++ri) {
    XnRtAliasHeap *h = &p->heaps[rel[ri].heap_idx];
    const uint64_t off = xnRtAliasFitOffset(h, ti->metal_size, ti->metal_align, norm, nruns, p->cfg.share_pct);
    if (off == XN_RT_ALIAS_NO_FIT) continue;
    const uint32_t old_ns = h->nslots;
    uint32_t sid = 0u;
    if (!xnRtAliasHeapPushSlot_(h, off, off + ti->metal_size, ti->metal_size, norm, nruns, &sid)) {
      if (rel != rel_s) free(rel);
      p->stats.fallbacks[XN_RTA_FB_HEAP_ALLOC_FAIL]++;
      return 0;
    }
    xnRtAliasSyncHeapShared_(p, h, old_ns);
    p->stats.placed_total++;
    p->stats.placed_reused++;
    p->stats.live_textures++;
    p->stats.live_standalone_bytes += ti->metal_size;
    xnRtAliasUpdatePeaks_(p);
    *out = (XnRtAliasPlacement){
      .heap_id = h->heap_id, .slot_id = sid, .mtl_heap = h->mtl_heap, .heap_ref = h->href,
      .offset = off, .size = ti->metal_size, .heap_size = h->heap_size, .reused_heap = 1u,
      .overlaps_old = 0u, .became_shared = (old_ns == 1u && h->nslots > 1u) ? 1u : 0u
    };
    if (rel != rel_s) free(rel);
    return 1;
  }
  if (nrel > 0u) p->stats.overflow_new_heap++;
  if (rel != rel_s) free(rel);

  // Pass 2: allocate a new exact-sized placement heap for this texture (0 wasted bytes if never aliased).
  uint64_t halign = (ti->metal_align > XN_RT_ALIAS_HEAP_MIN_ALIGN) ? ti->metal_align : XN_RT_ALIAS_HEAP_MIN_ALIGN;
  int ovf = 0;
  uint64_t req_size = xnRtAliasAlignUp(ti->metal_size, halign, &ovf);
  if (ovf || !p->backend.alloc_heap) {
    p->stats.fallbacks[XN_RTA_FB_OVERFLOW]++;
    return 0;
  }
  uint64_t actual_size = 0ull;
  void *mtl_heap = p->backend.alloc_heap(p->backend.ctx, req_size, ti->compat_class, &actual_size);
  if (!mtl_heap || actual_size < ti->metal_size) {
    if (mtl_heap && p->backend.free_heap) p->backend.free_heap(p->backend.ctx, mtl_heap, actual_size);
    p->stats.fallbacks[XN_RTA_FB_HEAP_ALLOC_FAIL]++;
    return 0;
  }
  // Find a dead heap slot to reuse or grow pool->heaps[].
  uint32_t hidx = UINT32_MAX;
  for (uint32_t i = 0u; i < p->nheaps; ++i) {
    if (p->heaps[i].dead) { hidx = i; break; }
  }
  if (hidx == UINT32_MAX) {
    if (p->nheaps == p->cap_heaps) {
      uint32_t nc = p->cap_heaps ? (p->cap_heaps * 2u) : 16u;
      XnRtAliasHeap *nh = (XnRtAliasHeap *)realloc(p->heaps, (size_t)nc * sizeof *nh);
      if (!nh) {
        if (p->backend.free_heap) p->backend.free_heap(p->backend.ctx, mtl_heap, actual_size);
        p->stats.fallbacks[XN_RTA_FB_HEAP_ALLOC_FAIL]++;
        return 0;
      }
      p->heaps = nh;
      p->cap_heaps = nc;
    }
    hidx = p->nheaps++;
  }
  XnRtAliasHeapRef *href = xnRtAliasHeapRefCreate_(0u);
  if (!href) {
    if (p->backend.free_heap) p->backend.free_heap(p->backend.ctx, mtl_heap, actual_size);
    p->stats.fallbacks[XN_RTA_FB_HEAP_ALLOC_FAIL]++;
    return 0;
  }
  XnRtAliasHeap *h = &p->heaps[hidx];
  memset(h, 0, sizeof *h);
  h->heap_id = p->next_heap_id++;
  if (!h->heap_id) h->heap_id = p->next_heap_id++;
  h->mtl_heap = mtl_heap;
  h->href = href;
  h->heap_size = actual_size;
  h->compat_class = ti->compat_class;
  uint32_t sid = 0u;
  if (!xnRtAliasHeapPushSlot_(h, 0ull, ti->metal_size, ti->metal_size, norm, nruns, &sid)) {
    free(h->slots);
    xnRtAliasHeapRefRelease(h->href);
    memset(h, 0, sizeof *h);
    h->dead = 1u;
    if (p->backend.free_heap) p->backend.free_heap(p->backend.ctx, mtl_heap, actual_size);
    p->stats.fallbacks[XN_RTA_FB_HEAP_ALLOC_FAIL]++;
    return 0;
  }
  xnRtAliasSyncHeapShared_(p, h, 0u);
  p->stats.heaps_created++;
  p->stats.live_heaps++;
  p->stats.live_heap_bytes += actual_size;
  p->stats.placed_total++;
  p->stats.live_textures++;
  p->stats.live_standalone_bytes += ti->metal_size;
  xnRtAliasUpdatePeaks_(p);
  *out = (XnRtAliasPlacement){
    .heap_id = h->heap_id, .slot_id = sid, .mtl_heap = mtl_heap, .heap_ref = h->href,
    .offset = 0ull, .size = ti->metal_size, .heap_size = actual_size, .reused_heap = 0u,
    .overlaps_old = 0u, .became_shared = 0u
  };
  return 1;
}

// Reverts a fresh placement when Metal's [heap newTextureWithDescriptor:offset:] returns nil.
static inline void xnRtAliasCancelPlacement(XnRtAliasPool *p, uint64_t heap_id, uint32_t slot_id,
                                            uint8_t was_reused_heap) {
  if (!p) return;
  p->stats.fallbacks[XN_RTA_FB_TEX_ALLOC_FAIL]++;
  XnRtAliasHeap *h = xnRtAliasFindHeap_(p, heap_id);
  if (!h) return;
  const uint32_t old_ns = h->nslots;
  for (uint32_t i = 0u; i < h->nslots; ++i) {
    if (h->slots[i].slot_id == slot_id && h->slots[i].live) {
      const uint64_t sb = h->slots[i].standalone_bytes;
      free(h->slots[i].runs);
      if (i + 1u < h->nslots) h->slots[i] = h->slots[h->nslots - 1u];
      h->nslots--;
      if (h->live_count > 0u) h->live_count--;
      if (h->total_placed > 0u) h->total_placed--;
      if (p->stats.placed_total > 0u) p->stats.placed_total--;
      if (was_reused_heap && p->stats.placed_reused > 0u) p->stats.placed_reused--;
      if (p->stats.live_textures > 0u) p->stats.live_textures--;
      p->stats.live_standalone_bytes =
          (p->stats.live_standalone_bytes >= sb) ? (p->stats.live_standalone_bytes - sb) : 0ull;
      break;
    }
  }
  xnRtAliasSyncHeapShared_(p, h, old_ns);
  if (h->live_count == 0u && h->nslots == 0u) {
    void *raw = h->mtl_heap;
    uint64_t hsz = h->heap_size;
    XnRtAliasHeapRef *hr = h->href;
    free(h->slots);
    memset(h, 0, sizeof *h);
    h->dead = 1u;
    xnRtAliasHeapRefRelease(hr);
    if (p->stats.live_heaps > 0u) p->stats.live_heaps--;
    p->stats.live_heap_bytes = (p->stats.live_heap_bytes >= hsz) ? (p->stats.live_heap_bytes - hsz) : 0ull;
    p->stats.heaps_retired++;
    if (p->backend.free_heap && raw) p->backend.free_heap(p->backend.ctx, raw, hsz);
  }
}

// Upgrades a texture's usage inside the pool. Keeps its exact physical runs, so it stays in a shared heap:
// - `allow_overlap_old != 0` (nothing to copy): tries the same offset in `old_heap` first, then any compatible aliased heap, then a fresh
//   placement heap.
// - `allow_overlap_old == 0` (the GPU has used it): never overlaps `old_slot` or an unretired tombstone, or `[enc copyFromTexture:oldTex
//   toTexture:newTex]` would corrupt itself.
// The caller must call `xnRtAliasCommitUpgrade()` after committing newTex or `xnRtAliasCancelUpgrade()` on failure.
static inline int xnRtAliasUpgradeSlot(XnRtAliasPool *p, uint64_t old_heap_id, uint32_t old_slot_id,
                                       uint64_t new_size, uint64_t new_align, uint32_t new_compat_class,
                                       int allow_overlap_old, uint64_t ended_ticket,
                                       XnRtAliasPlacement *out) {
  if (out) memset(out, 0, sizeof *out);
  if (!p || !p->cfg.enabled || !out || !old_heap_id || !old_slot_id ||
      !new_size || !xnRtAliasIsPow2(new_align)) return 0;
  XnRtAliasHeap *oh = xnRtAliasFindHeap_(p, old_heap_id);
  if (!oh) return 0;
  uint32_t os_idx = UINT32_MAX;
  for (uint32_t i = 0u; i < oh->nslots; ++i) {
    if (oh->slots[i].slot_id == old_slot_id && oh->slots[i].live) { os_idx = i; break; }
  }
  if (os_idx == UINT32_MAX) return 0;
  const uint32_t nruns = oh->slots[os_idx].nruns;
  if (!nruns || nruns > XN_RT_ALIAS_MAX_RUNS || !oh->slots[os_idx].runs) return 0;
  XnRtAliasRun norm[XN_RT_ALIAS_MAX_RUNS];
  memcpy(norm, oh->slots[os_idx].runs, (size_t)nruns * sizeof norm[0]);
  const uint64_t old_lo = oh->slots[os_idx].lo;
  const uint64_t old_hi = oh->slots[os_idx].hi;

  (void)xnRtAliasDrainRetired(p, ended_ticket);
  oh = xnRtAliasFindHeap_(p, old_heap_id);
  if (!oh) return 0;

  // Fast path (!needs_copy): exact same offset inside the same placement heap.
  if (allow_overlap_old && oh->compat_class == new_compat_class &&
      (old_lo % new_align) == 0ull && new_size <= oh->heap_size && old_lo <= oh->heap_size - new_size) {
    const uint64_t end = old_lo + new_size;
    int ok = 1;
    for (uint32_t i = 0u; i < oh->nslots; ++i) {
      if (oh->slots[i].slot_id == old_slot_id) continue;
      if (oh->slots[i].lo < end && old_lo < oh->slots[i].hi) {
        if (!xnRtAliasRunsAlias(oh->slots[i].runs, oh->slots[i].nruns, norm, nruns, p->cfg.share_pct)) {
          ok = 0;
          break;
        }
      }
    }
    if (ok) {
      const uint32_t old_ns = oh->nslots;
      uint32_t sid = 0u;
      if (!xnRtAliasHeapPushSlot_(oh, old_lo, end, new_size, norm, nruns, &sid)) return 0;
      xnRtAliasSyncHeapShared_(p, oh, old_ns);
      p->stats.live_textures++;
      p->stats.live_standalone_bytes += new_size;
      *out = (XnRtAliasPlacement){
        .heap_id = oh->heap_id, .slot_id = sid, .mtl_heap = oh->mtl_heap, .heap_ref = oh->href,
        .offset = old_lo, .size = new_size, .heap_size = oh->heap_size,
        .reused_heap = 1u, .overlaps_old = 1u,
        .became_shared = (old_ns == 1u && oh->nslots > 1u) ? 1u : 0u
      };
      return 1;
    }
  }

  // Pass 1: fit into any compatible live heap containing a physically aliased slot.
  XnRtAliasRelHeap_ rel_s[64];
  XnRtAliasRelHeap_ *rel = rel_s;
  uint32_t nrel = 0u, cap_rel = 64u;
  for (uint32_t hi = 0u; hi < p->nheaps; ++hi) {
    const XnRtAliasHeap *h = &p->heaps[hi];
    if (h->dead || h->compat_class != new_compat_class || h->nslots == 0u) continue;
    uint64_t shared = 0ull;
    for (uint32_t si = 0u; si < h->nslots; ++si) {
      if (xnRtAliasRunsAlias(h->slots[si].runs, h->slots[si].nruns, norm, nruns, p->cfg.share_pct)) {
        shared += xnRtAliasRunsOverlap(h->slots[si].runs, h->slots[si].nruns, norm, nruns);
      }
    }
    if (!shared) continue;
    if (nrel == cap_rel) {
      uint32_t nc = cap_rel * 2u;
      XnRtAliasRelHeap_ *nr = (rel == rel_s)
                                  ? (XnRtAliasRelHeap_ *)malloc((size_t)nc * sizeof *nr)
                                  : (XnRtAliasRelHeap_ *)realloc(rel, (size_t)nc * sizeof *nr);
      if (!nr) break;
      if (rel == rel_s) memcpy(nr, rel_s, (size_t)nrel * sizeof *nr);
      rel = nr;
      cap_rel = nc;
    }
    rel[nrel++] = (XnRtAliasRelHeap_){ hi, shared, h->heap_id };
  }
  if (nrel > 1u) qsort(rel, nrel, sizeof rel[0], xnRtAliasCmpRelHeap_);
  for (uint32_t ri = 0u; ri < nrel; ++ri) {
    XnRtAliasHeap *h = &p->heaps[rel[ri].heap_idx];
    const int is_old_h = (h->heap_id == old_heap_id);
    const uint64_t off = allow_overlap_old
                             ? xnRtAliasFitOffset(h, new_size, new_align, norm, nruns, p->cfg.share_pct)
                             : xnRtAliasFitInSlotsExcluding_(h->slots, h->nslots, new_size, new_align,
                                                             norm, nruns, p->cfg.share_pct, h->heap_size,
                                                             is_old_h ? old_slot_id : 0u, 1);
    if (off == XN_RT_ALIAS_NO_FIT) continue;
    const uint32_t old_ns = h->nslots;
    uint32_t sid = 0u;
    if (!xnRtAliasHeapPushSlot_(h, off, off + new_size, new_size, norm, nruns, &sid)) {
      if (rel != rel_s) free(rel);
      return 0;
    }
    xnRtAliasSyncHeapShared_(p, h, old_ns);
    p->stats.live_textures++;
    p->stats.live_standalone_bytes += new_size;
    const uint8_t ov_old = (is_old_h && off < old_hi && old_lo < off + new_size) ? 1u : 0u;
    *out = (XnRtAliasPlacement){
      .heap_id = h->heap_id, .slot_id = sid, .mtl_heap = h->mtl_heap, .heap_ref = h->href,
      .offset = off, .size = new_size, .heap_size = h->heap_size,
      .reused_heap = 1u, .overlaps_old = ov_old,
      .became_shared = (old_ns == 1u && h->nslots > 1u) ? 1u : 0u
    };
    if (rel != rel_s) free(rel);
    return 1;
  }
  if (rel != rel_s) free(rel);

  // Pass 2: allocate a new exact-sized placement heap (subsequent upgraded aliases will pack into it).
  uint64_t halign = (new_align > XN_RT_ALIAS_HEAP_MIN_ALIGN) ? new_align : XN_RT_ALIAS_HEAP_MIN_ALIGN;
  int ovf = 0;
  uint64_t req_size = xnRtAliasAlignUp(new_size, halign, &ovf);
  if (ovf || !p->backend.alloc_heap) return 0;
  uint64_t actual_size = 0ull;
  void *mtl_heap = p->backend.alloc_heap(p->backend.ctx, req_size, new_compat_class, &actual_size);
  if (!mtl_heap || actual_size < new_size) {
    if (mtl_heap && p->backend.free_heap) p->backend.free_heap(p->backend.ctx, mtl_heap, actual_size);
    return 0;
  }
  uint32_t hidx = UINT32_MAX;
  for (uint32_t i = 0u; i < p->nheaps; ++i) {
    if (p->heaps[i].dead) { hidx = i; break; }
  }
  if (hidx == UINT32_MAX) {
    if (p->nheaps == p->cap_heaps) {
      uint32_t nc = p->cap_heaps ? (p->cap_heaps * 2u) : 16u;
      XnRtAliasHeap *nh = (XnRtAliasHeap *)realloc(p->heaps, (size_t)nc * sizeof *nh);
      if (!nh) {
        if (p->backend.free_heap) p->backend.free_heap(p->backend.ctx, mtl_heap, actual_size);
        return 0;
      }
      p->heaps = nh;
      p->cap_heaps = nc;
    }
    hidx = p->nheaps++;
  }
  XnRtAliasHeapRef *href = xnRtAliasHeapRefCreate_(0u);
  if (!href) {
    if (p->backend.free_heap) p->backend.free_heap(p->backend.ctx, mtl_heap, actual_size);
    return 0;
  }
  XnRtAliasHeap *h = &p->heaps[hidx];
  memset(h, 0, sizeof *h);
  h->heap_id = p->next_heap_id++;
  if (!h->heap_id) h->heap_id = p->next_heap_id++;
  h->mtl_heap = mtl_heap;
  h->href = href;
  h->heap_size = actual_size;
  h->compat_class = new_compat_class;
  uint32_t sid = 0u;
  if (!xnRtAliasHeapPushSlot_(h, 0ull, new_size, new_size, norm, nruns, &sid)) {
    free(h->slots);
    xnRtAliasHeapRefRelease(h->href);
    memset(h, 0, sizeof *h);
    h->dead = 1u;
    if (p->backend.free_heap) p->backend.free_heap(p->backend.ctx, mtl_heap, actual_size);
    return 0;
  }
  xnRtAliasSyncHeapShared_(p, h, 0u);
  p->stats.heaps_created++;
  p->stats.live_heaps++;
  p->stats.live_heap_bytes += actual_size;
  p->stats.live_textures++;
  p->stats.live_standalone_bytes += new_size;
  *out = (XnRtAliasPlacement){
    .heap_id = h->heap_id, .slot_id = sid, .mtl_heap = mtl_heap, .heap_ref = h->href,
    .offset = 0ull, .size = new_size, .heap_size = actual_size,
    .reused_heap = 0u, .overlaps_old = 0u, .became_shared = 0u
  };
  return 1;
}

// Reverts an uncommitted upgrade placement (without altering placed_total / placed_reused / fallbacks).
static inline void xnRtAliasCancelUpgrade(XnRtAliasPool *p, uint64_t heap_id, uint32_t slot_id) {
  if (!p) return;
  XnRtAliasHeap *h = xnRtAliasFindHeap_(p, heap_id);
  if (!h) return;
  const uint32_t old_ns = h->nslots;
  for (uint32_t i = 0u; i < h->nslots; ++i) {
    if (h->slots[i].slot_id == slot_id && h->slots[i].live) {
      const uint64_t sb = h->slots[i].standalone_bytes;
      free(h->slots[i].runs);
      if (i + 1u < h->nslots) h->slots[i] = h->slots[h->nslots - 1u];
      h->nslots--;
      if (h->live_count > 0u) h->live_count--;
      if (h->total_placed > 0u) h->total_placed--;
      if (p->stats.live_textures > 0u) p->stats.live_textures--;
      p->stats.live_standalone_bytes =
          (p->stats.live_standalone_bytes >= sb) ? (p->stats.live_standalone_bytes - sb) : 0ull;
      break;
    }
  }
  xnRtAliasSyncHeapShared_(p, h, old_ns);
  if (h->live_count == 0u && h->nslots == 0u) {
    void *raw = h->mtl_heap;
    uint64_t hsz = h->heap_size;
    XnRtAliasHeapRef *hr = h->href;
    free(h->slots);
    memset(h, 0, sizeof *h);
    h->dead = 1u;
    xnRtAliasHeapRefRelease(hr);
    if (p->stats.live_heaps > 0u) p->stats.live_heaps--;
    p->stats.live_heap_bytes = (p->stats.live_heap_bytes >= hsz) ? (p->stats.live_heap_bytes - hsz) : 0ull;
    p->stats.heaps_retired++;
    if (p->backend.free_heap && raw) p->backend.free_heap(p->backend.ctx, raw, hsz);
  }
}

// Commits an in-pool upgrade: transitions `old_slot` to a pinned tombstone (retire_ticket=UINT64_MAX)
// until `xnRtAliasRelease` supplies the actual retirement ticket after GPU copies/uses complete.
static inline void xnRtAliasCommitUpgrade(XnRtAliasPool *p, uint64_t old_heap_id, uint32_t old_slot_id,
                                          uint8_t in_place) {
  if (!p) return;
  XnRtAliasHeap *h = xnRtAliasFindHeap_(p, old_heap_id);
  if (h) {
    for (uint32_t i = 0u; i < h->nslots; ++i) {
      if (h->slots[i].slot_id == old_slot_id && h->slots[i].live) {
        const uint64_t sb = h->slots[i].standalone_bytes;
        h->slots[i].live = 0u;
        h->slots[i].retire_ticket = UINT64_MAX;
        if (h->live_count > 0u) h->live_count--;
        if (p->stats.live_textures > 0u) p->stats.live_textures--;
        p->stats.live_standalone_bytes =
            (p->stats.live_standalone_bytes >= sb) ? (p->stats.live_standalone_bytes - sb) : 0ull;
        break;
      }
    }
  }
  if (in_place) p->stats.upgrades_in_place++;
  else p->stats.upgrades_relocated++;
  xnRtAliasUpdatePeaks_(p);
}

// Marks a live slot as a tombstone until `ended_ticket >= retire_ticket`, then drains retired slots/heaps.
// Also finalizes pinned upgrade tombstones (live == 0 && retire_ticket == UINT64_MAX) once GPU retirement runs.
static inline void xnRtAliasRelease(XnRtAliasPool *p, uint64_t heap_id, uint32_t slot_id,
                                    uint64_t retire_ticket, uint64_t ended_ticket) {
  if (!p) return;
  XnRtAliasHeap *h = xnRtAliasFindHeap_(p, heap_id);
  if (!h) return;
  for (uint32_t i = 0u; i < h->nslots; ++i) {
    if (h->slots[i].slot_id == slot_id) {
      if (h->slots[i].live) {
        const uint64_t sb = h->slots[i].standalone_bytes;
        h->slots[i].live = 0u;
        h->slots[i].retire_ticket = retire_ticket;
        if (retire_ticket > h->max_retire_ticket) h->max_retire_ticket = retire_ticket;
        if (h->live_count > 0u) h->live_count--;
        if (p->stats.live_textures > 0u) p->stats.live_textures--;
        p->stats.live_standalone_bytes =
            (p->stats.live_standalone_bytes >= sb) ? (p->stats.live_standalone_bytes - sb) : 0ull;
        break;
      } else if (h->slots[i].retire_ticket == UINT64_MAX) {
        h->slots[i].retire_ticket = retire_ticket;
        if (retire_ticket > h->max_retire_ticket) h->max_retire_ticket = retire_ticket;
        break;
      }
    }
  }
  (void)xnRtAliasDrainRetired(p, ended_ticket);
}

static inline void xnRtAliasNoteUpgradeDetach(XnRtAliasPool *p) {
  if (!p) return;
  p->stats.upgrades_detached++;
  p->stats.fallbacks[XN_RTA_FB_UPGRADE]++;
}

static inline void xnRtAliasNoteExternalFallback(XnRtAliasPool *p, uint32_t reason) {
  if (!p || reason >= XN_RTA_FB_COUNT) return;
  p->stats.fallbacks[reason]++;
}

// Formats a single-line [RT_ALIAS_SHARE] telemetry summary.
static inline int xnRtAliasFormatStats(const XnRtAliasPool *p, const char *tag, char *buf, size_t cap) {
  if (!buf || !cap) return 0;
  if (!p) return snprintf(buf, cap, "[RT_ALIAS_SHARE] %s: uninitialized", tag ? tag : "");
  const XnRtAliasStats *s = &p->stats;
  const double live_stand_mb = (double)s->live_standalone_bytes / 1048576.0;
  const double live_heap_mb = (double)s->live_heap_bytes / 1048576.0;
  const double saved_mb = (s->live_standalone_bytes >= s->live_heap_bytes)
                              ? (double)(s->live_standalone_bytes - s->live_heap_bytes) / 1048576.0
                              : -((double)(s->live_heap_bytes - s->live_standalone_bytes) / 1048576.0);
  const double peak_heap_mb = (double)s->peak_heap_bytes / 1048576.0;
  const double peak_saved_mb = (double)s->peak_saved_bytes / 1048576.0;
  return snprintf(
      buf, cap,
      "[RT_ALIAS_SHARE] %s: on=%d min_kb=%llu pct=%u heaps=%llu/%llu/%llu(shared=%llu live=%.1fMiB peak=%.1fMiB) "
      "tex=%llu/%llu(reused=%llu standalone=%.1fMiB vs heap=%.1fMiB saved=%.1fMiB peak_saved=%.1fMiB) "
      "ovf_new=%llu upg_ip=%llu upg_reloc=%llu upg_detach=%llu tomb_reap=%llu "
      "fb(inelig=%llu small=%llu unbacked=%llu runs=%llu heap=%llu tex=%llu)",
      tag ? tag : "stats", p->cfg.enabled, (unsigned long long)(p->cfg.min_bytes >> 10), p->cfg.share_pct,
      (unsigned long long)s->live_heaps, (unsigned long long)s->heaps_created, (unsigned long long)s->heaps_retired,
      (unsigned long long)s->shared_heaps, live_heap_mb, peak_heap_mb,
      (unsigned long long)s->live_textures, (unsigned long long)s->placed_total,
      (unsigned long long)s->placed_reused, live_stand_mb, live_heap_mb, saved_mb, peak_saved_mb,
      (unsigned long long)s->overflow_new_heap,
      (unsigned long long)s->upgrades_in_place, (unsigned long long)s->upgrades_relocated,
      (unsigned long long)s->upgrades_detached,
      (unsigned long long)s->tombstones_reclaimed,
      (unsigned long long)s->fallbacks[XN_RTA_FB_INELIGIBLE],
      (unsigned long long)s->fallbacks[XN_RTA_FB_TOO_SMALL],
      (unsigned long long)s->fallbacks[XN_RTA_FB_UNBACKED],
      (unsigned long long)s->fallbacks[XN_RTA_FB_RUNS_OVERFLOW],
      (unsigned long long)s->fallbacks[XN_RTA_FB_HEAP_ALLOC_FAIL],
      (unsigned long long)s->fallbacks[XN_RTA_FB_TEX_ALLOC_FAIL]);
}

// Which placement-heap slot (MTLTexture) most recently wrote into each shared heap, per consumer domain (Disp, Blit, Render) and per
// encoder scope (enc_* in the open encoder, prev_* before it). Exec thread only.
// - Writing slot A and later accessing the same slot A needs no ResourceAlias; a normal barrier is enough.
// - Writing slot A and later accessing another slot of the same heap must emit MTL4VisibilityOptionResourceAlias on the producer
//   stage(s).
// - `slot_* == 0` within a non-zero domain: several slots wrote without a VIS flush, a conflict for any slot in that heap.
// - `heap_id == 0` is a global wildcard (e.g. a GLOBAL_HEAP image-writing shader): a conflict for any shared-heap texture.
// - Table overflow (> XN_RTA_TRACK_CAP dirty heaps): xnRtAliasTrackWrite() returns 1 and the caller must set encAliasDirty* /
//   prevAliasDirty* instead.

#define XN_RTA_TRACK_CAP 32u

typedef struct {
  uint64_t heap_id;     // >0 = specific shared heap; 0 = global wildcard
  uint32_t slot_disp;   // single unflushed writer slot for Disp (0 = none or multi-writer wildcard)
  uint32_t slot_blit;   // single unflushed writer slot for Blit (0 = none or multi-writer wildcard)
  uint32_t slot_render; // single unflushed writer slot for Render (0 = none or multi-writer wildcard)
  uint32_t _pad;
  uint64_t enc_disp, enc_blit, enc_render;
  uint64_t prev_disp, prev_blit, prev_render;
} XnRtAliasDirtyEntry;

typedef struct {
  XnRtAliasDirtyEntry entries[XN_RTA_TRACK_CAP];
  uint32_t count;
} XnRtAliasTracker;

typedef struct {
  uint64_t enc_disp, enc_blit, enc_render;
  uint64_t prev_disp, prev_blit, prev_render;
} XnRtAliasConflict;

static inline void xnRtAliasTrackReset(XnRtAliasTracker *t) {
  if (t) t->count = 0u;
}

static inline int xnRtAliasTrackHasAny(const XnRtAliasTracker *t) {
  return (t && t->count > 0u) ? 1 : 0;
}

static inline void xnRtAliasTrackCompact_(XnRtAliasTracker *t) {
  uint32_t w = 0u;
  for (uint32_t i = 0u; i < t->count; ++i) {
    XnRtAliasDirtyEntry *e = &t->entries[i];
    if ((e->enc_disp | e->prev_disp) == 0ull) e->slot_disp = 0u;
    if ((e->enc_blit | e->prev_blit) == 0ull) e->slot_blit = 0u;
    if ((e->enc_render | e->prev_render) == 0ull) e->slot_render = 0u;
    if ((e->enc_disp | e->enc_blit | e->enc_render | e->prev_disp | e->prev_blit | e->prev_render) != 0ull) {
      if (w != i) t->entries[w] = *e;
      w++;
    }
  }
  t->count = w;
}

static inline void xnRtAliasTrackUpdateDom_(uint32_t *dom_slot, uint64_t *dom_enc, uint64_t *dom_prev,
                                            uint64_t heap_id, uint32_t slot_id,
                                            uint64_t enc_s, uint64_t prev_s) {
  if (!enc_s && !prev_s) return;
  if (heap_id == 0ull || slot_id == 0u) {
    *dom_slot = 0u;
  } else if ((*dom_enc | *dom_prev) == 0ull) {
    *dom_slot = slot_id;
  } else if (*dom_slot != slot_id) {
    *dom_slot = 0u;
  }
  *dom_enc  |= enc_s;
  *dom_prev |= prev_s;
}

// Records an unflushed write to (heap_id, slot_id). Use heap_id=0, slot_id=0 for a global wildcard writer. Returns 0 on success, 1 on
// table overflow (the caller must then set the global alias-dirty masks).
static inline int xnRtAliasTrackWrite(XnRtAliasTracker *t, uint64_t heap_id, uint32_t slot_id,
                                      uint64_t enc_stages, uint64_t prev_stages) {
  if (!t) return 1;
  if (!enc_stages && !prev_stages) return 0;
  for (uint32_t i = 0u; i < t->count; ++i) {
    XnRtAliasDirtyEntry *e = &t->entries[i];
    if (e->heap_id == heap_id) {
      xnRtAliasTrackUpdateDom_(&e->slot_disp,   &e->enc_disp,   &e->prev_disp,   heap_id, slot_id, enc_stages, prev_stages);
      xnRtAliasTrackUpdateDom_(&e->slot_blit,   &e->enc_blit,   &e->prev_blit,   heap_id, slot_id, enc_stages, prev_stages);
      xnRtAliasTrackUpdateDom_(&e->slot_render, &e->enc_render, &e->prev_render, heap_id, slot_id, enc_stages, prev_stages);
      return 0;
    }
  }
  if (t->count >= XN_RTA_TRACK_CAP) return 1;
  XnRtAliasDirtyEntry *e = &t->entries[t->count++];
  memset(e, 0, sizeof *e);
  e->heap_id = heap_id;
  const uint32_t sid = (heap_id == 0ull) ? 0u : slot_id;
  e->slot_disp = e->slot_blit = e->slot_render = sid;
  e->enc_disp = e->enc_blit = e->enc_render = enc_stages;
  e->prev_disp = e->prev_blit = e->prev_render = prev_stages;
  return 0;
}

// Folds all intra-encoder dirty bits into the cross-encoder prev_* bits; called where shut() is.
static inline void xnRtAliasTrackOnShut(XnRtAliasTracker *t) {
  if (!t) return;
  for (uint32_t i = 0u; i < t->count; ++i) {
    XnRtAliasDirtyEntry *e = &t->entries[i];
    e->prev_disp   |= e->enc_disp;
    e->prev_blit   |= e->enc_blit;
    e->prev_render |= e->enc_render;
    e->enc_disp = e->enc_blit = e->enc_render = 0ull;
  }
}

static inline void xnRtAliasTrackClearEncAll(XnRtAliasTracker *t) {
  if (!t || !t->count) return;
  for (uint32_t i = 0u; i < t->count; ++i) {
    t->entries[i].enc_disp = 0ull;
    t->entries[i].enc_blit = 0ull;
    t->entries[i].enc_render = 0ull;
  }
  xnRtAliasTrackCompact_(t);
}

static inline void xnRtAliasTrackClearEncDisp(XnRtAliasTracker *t, uint64_t after) {
  if (!t || !t->count || !after) return;
  for (uint32_t i = 0u; i < t->count; ++i) t->entries[i].enc_disp &= ~after;
  xnRtAliasTrackCompact_(t);
}

static inline void xnRtAliasTrackClearEncBlit(XnRtAliasTracker *t, uint64_t after) {
  if (!t || !t->count || !after) return;
  for (uint32_t i = 0u; i < t->count; ++i) t->entries[i].enc_blit &= ~after;
  xnRtAliasTrackCompact_(t);
}

static inline void xnRtAliasTrackClearPrevDisp(XnRtAliasTracker *t, uint64_t after) {
  if (!t || !t->count || !after) return;
  for (uint32_t i = 0u; i < t->count; ++i) t->entries[i].prev_disp &= ~after;
  xnRtAliasTrackCompact_(t);
}

static inline void xnRtAliasTrackClearPrevBlit(XnRtAliasTracker *t, uint64_t after) {
  if (!t || !t->count || !after) return;
  for (uint32_t i = 0u; i < t->count; ++i) t->entries[i].prev_blit &= ~after;
  xnRtAliasTrackCompact_(t);
}

static inline void xnRtAliasTrackClearPrevRender(XnRtAliasTracker *t, uint64_t after) {
  if (!t || !t->count || !after) return;
  for (uint32_t i = 0u; i < t->count; ++i) t->entries[i].prev_render &= ~after;
  xnRtAliasTrackCompact_(t);
}

// Checks whether accessing (heap_id, slot_id) conflicts with any unflushed write to a different slot in the same heap (or a global
// wildcard heap_id==0). Returns 1 iff at least one stage mask is non-zero.
static inline int xnRtAliasTrackCheckConflict(const XnRtAliasTracker *t, uint64_t heap_id, uint32_t slot_id,
                                              XnRtAliasConflict *out) {
  XnRtAliasConflict c;
  memset(&c, 0, sizeof c);
  if (out) *out = c;
  if (!t || !t->count || !heap_id) return 0;
  for (uint32_t i = 0u; i < t->count; ++i) {
    const XnRtAliasDirtyEntry *e = &t->entries[i];
    const int is_glob = (e->heap_id == 0ull);
    if (!is_glob && e->heap_id != heap_id) continue;
    if ((e->enc_disp | e->prev_disp) != 0ull && (is_glob || e->slot_disp == 0u || e->slot_disp != slot_id)) {
      c.enc_disp  |= e->enc_disp;
      c.prev_disp |= e->prev_disp;
    }
    if ((e->enc_blit | e->prev_blit) != 0ull && (is_glob || e->slot_blit == 0u || e->slot_blit != slot_id)) {
      c.enc_blit  |= e->enc_blit;
      c.prev_blit |= e->prev_blit;
    }
    if ((e->enc_render | e->prev_render) != 0ull && (is_glob || e->slot_render == 0u || e->slot_render != slot_id)) {
      c.enc_render  |= e->enc_render;
      c.prev_render |= e->prev_render;
    }
  }
  if (out) *out = c;
  return ((c.enc_disp | c.enc_blit | c.enc_render | c.prev_disp | c.prev_blit | c.prev_render) != 0ull) ? 1 : 0;
}

// Collects all unflushed dirty stages across every tracked shared heap (for opaque / GLOBAL_HEAP consumers).
static inline int xnRtAliasTrackCollectAll(const XnRtAliasTracker *t, XnRtAliasConflict *out) {
  XnRtAliasConflict c;
  memset(&c, 0, sizeof c);
  if (out) *out = c;
  if (!t || !t->count) return 0;
  for (uint32_t i = 0u; i < t->count; ++i) {
    const XnRtAliasDirtyEntry *e = &t->entries[i];
    c.enc_disp    |= e->enc_disp;
    c.enc_blit    |= e->enc_blit;
    c.enc_render  |= e->enc_render;
    c.prev_disp   |= e->prev_disp;
    c.prev_blit   |= e->prev_blit;
    c.prev_render |= e->prev_render;
  }
  if (out) *out = c;
  return ((c.enc_disp | c.enc_blit | c.enc_render | c.prev_disp | c.prev_blit | c.prev_render) != 0ull) ? 1 : 0;
}

#ifdef __cplusplus
}
#endif
#endif
