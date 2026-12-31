// Check how render targets and depth textures share placement heaps without a Metal device.
#include <assert.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "exec_rt_alias.h"

#define MiB (1024ull * 1024ull)
#define KiB (1024ull)
#define PG  (65536ull)

typedef struct {
  uint64_t next_id;
  uint64_t alloc_calls;
  uint64_t free_calls;
  uint64_t live_heaps;
  uint64_t live_bytes;
  int fail_next;
  int fail_all;
  uint64_t round_up_to; // optional device heap size rounding
} MockBackend;

static void *mock_alloc(void *ctx, uint64_t bytes, uint32_t compat_class, uint64_t *actual_size_out) {
  (void)compat_class;
  MockBackend *mb = (MockBackend *)ctx;
  if (mb->fail_all || mb->fail_next) {
    if (mb->fail_next) mb->fail_next = 0;
    if (actual_size_out) *actual_size_out = 0ull;
    return NULL;
  }
  uint64_t sz = bytes;
  if (mb->round_up_to > 1ull) {
    int ovf = 0;
    sz = xnRtAliasAlignUp(sz, mb->round_up_to, &ovf);
    assert(!ovf);
  }
  mb->alloc_calls++;
  mb->live_heaps++;
  mb->live_bytes += sz;
  uint64_t *tok = (uint64_t *)malloc(sizeof(uint64_t));
  assert(tok != NULL);
  *tok = ++mb->next_id;
  if (actual_size_out) *actual_size_out = sz;
  return tok;
}

static void mock_free(void *ctx, void *mtl_heap, uint64_t heap_size) {
  MockBackend *mb = (MockBackend *)ctx;
  assert(mtl_heap != NULL);
  assert(mb->live_heaps > 0ull);
  assert(mb->live_bytes >= heap_size);
  mb->free_calls++;
  mb->live_heaps--;
  mb->live_bytes -= heap_size;
  free(mtl_heap);
}

static XnRtAliasTexInfo make_rt(uint64_t va, uint64_t guest_bytes, uint64_t metal_size, uint64_t metal_align) {
  XnRtAliasTexInfo ti;
  memset(&ti, 0, sizeof ti);
  ti.va = va;
  ti.guest_bytes = guest_bytes;
  ti.metal_size = metal_size;
  ti.metal_align = metal_align;
  ti.width = 1920u;
  ti.height = 1080u;
  ti.depth = 1u;
  ti.levels = 1u;
  ti.slices = 1u;
  ti.samples = 1u;
  ti.format = 70u; // RGBA8Unorm
  ti.type = 2u;    // 2D
  ti.usage = 1u | 4u; // ShaderRead | RenderTarget
  ti.d3d_flags = 1u;  // ALLOW_RENDER_TARGET
  ti.compat_class = 0x22u;
  return ti;
}

// Verifies fundamental pool soundness invariant: inside every live heap, NO two slots (live or tombstone)
// that do NOT physically alias may overlap in [lo, hi), every slot is aligned & within [0, heap_size],
// and live stats match exact slot sums.
static void verify_pool_invariants(const XnRtAliasPool *p, const MockBackend *mb) {
  uint64_t live_heaps = 0ull, shared_heaps = 0ull, live_heap_bytes = 0ull, live_tex = 0ull, live_stand = 0ull;
  for (uint32_t hi = 0u; hi < p->nheaps; ++hi) {
    const XnRtAliasHeap *h = &p->heaps[hi];
    if (h->dead) continue;
    live_heaps++;
    if (h->nslots > 1u) shared_heaps++;
    assert(h->href != NULL);
    assert(xnRtAliasHeapRefIsShared(h->href) == (h->nslots > 1u ? 1 : 0));
    live_heap_bytes += h->heap_size;
    uint32_t h_live = 0u;
    for (uint32_t i = 0u; i < h->nslots; ++i) {
      const XnRtAliasSlot *a = &h->slots[i];
      assert(a->lo < a->hi);
      assert(a->hi <= h->heap_size);
      if (a->live) {
        h_live++;
        live_tex++;
        live_stand += a->standalone_bytes;
      }
      for (uint32_t j = i + 1u; j < h->nslots; ++j) {
        const XnRtAliasSlot *b = &h->slots[j];
        const int heap_ov = (a->lo < b->hi && b->lo < a->hi);
        if (heap_ov) {
          assert(xnRtAliasRunsAlias(a->runs, a->nruns, b->runs, b->nruns, p->cfg.share_pct) == 1);
        }
      }
    }
    assert(h_live == h->live_count);
  }
  assert(live_heaps == p->stats.live_heaps);
  assert(shared_heaps == p->stats.shared_heaps);
  assert(live_heap_bytes == p->stats.live_heap_bytes);
  assert(live_tex == p->stats.live_textures);
  assert(live_stand == p->stats.live_standalone_bytes);
  if (mb) {
    assert(mb->live_heaps == live_heaps);
    assert(mb->live_bytes == live_heap_bytes);
  }
}

static void test_config_parsing(void) {
  // Default (NULL): disabled, 1 MiB min, 50% share.
  XnRtAliasConfig c = xnRtAliasConfigParse(NULL);
  assert(c.enabled == 0);
  assert(c.min_bytes == 1u * MiB);
  assert(c.share_pct == 50u);
  c = xnRtAliasConfigParse("0");
  assert(c.enabled == 0);
  c = xnRtAliasConfigParse("1");
  assert(c.enabled == 1);
}

static void test_physical_runs_and_overlap(void) {
  // Unsorted, duplicate, contiguous, and disjoint runs -> normalize MUST coalesce contiguous but NEVER bridge gaps.
  XnRtAliasRun a[] = {
    { 30 * PG, 40 * PG },
    { 10 * PG, 20 * PG },
    { 20 * PG, 25 * PG }, // contiguous with [10, 20)
    { 15 * PG, 22 * PG }, // overlapping inside [10, 25)
    { 50 * PG, 50 * PG }, // empty -> dropped
  };
  uint32_t na = xnRtAliasRunsNormalize(a, 5u);
  assert(na == 2u);
  assert(a[0].lo == 10 * PG && a[0].hi == 25 * PG);
  assert(a[1].lo == 30 * PG && a[1].hi == 40 * PG);
  assert(xnRtAliasRunsBytes(a, na) == 25 * PG);

  // Disjoint run in the gap [25, 30) MUST have 0 overlap!
  XnRtAliasRun gap[] = { { 25 * PG, 30 * PG } };
  assert(xnRtAliasRunsOverlap(a, na, gap, 1u) == 0ull);
  assert(xnRtAliasRunsAlias(a, na, gap, 1u, 0u) == 0);
  assert(xnRtAliasRunsAlias(a, na, gap, 1u, 50u) == 0);

  // Partial overlap: 4 pages shared out of 10 pages smaller (40%):
  //  - share_pct=50 -> NOT aliased (0)
  //  - share_pct=40 -> aliased (1)
  //  - share_pct=0  -> aliased (1)
  XnRtAliasRun p[] = { { 21 * PG, 31 * PG } }; // overlaps [21,25) = 4 pages + [30,31) = 1 page = 5 pages -> 50%!
  assert(xnRtAliasRunsOverlap(a, na, p, 1u) == 5 * PG);
  assert(xnRtAliasRunsAlias(a, na, p, 1u, 50u) == 1);
  assert(xnRtAliasRunsAlias(a, na, p, 1u, 51u) == 0);

  XnRtAliasRun tail[] = { { 39 * PG, 49 * PG } }; // 1 page out of 10 = 10% (tail overlap!)
  assert(xnRtAliasRunsOverlap(a, na, tail, 1u) == 1 * PG);
  assert(xnRtAliasRunsAlias(a, na, tail, 1u, 50u) == 0);
  assert(xnRtAliasRunsAlias(a, na, tail, 1u, 0u) == 1);
}

static void test_three_way_partial_overlap_and_alignment(void) {
  MockBackend mb = {0};
  XnRtAliasPool pool;
  XnRtAliasConfig cfg = xnRtAliasConfigParse("1");
  XnRtAliasBackend be = { &mb, mock_alloc, mock_free };
  xnRtAliasPoolInit(&pool, cfg, be);

  // A: 16 MiB over phys pages [0..256)
  XnRtAliasRun ra[] = { { 0 * PG, 256 * PG } };
  XnRtAliasTexInfo ta = make_rt(0x8100000000ull, 16 * MiB, 16 * MiB, 64 * KiB);
  XnRtAliasPlacement pa;
  assert(xnRtAliasPlace(&pool, &ta, ra, 1u, 0ull, &pa) == 1);
  assert(pa.offset == 0ull && pa.reused_heap == 0u && pa.heap_size == 16 * MiB);

  // B: 8 MiB over phys pages [0..128) at a DIFFERENT guest VA (multi-VA aliasing!)
  XnRtAliasRun rb[] = { { 0 * PG, 128 * PG } };
  XnRtAliasTexInfo tb = make_rt(0x8200000000ull, 8 * MiB, 8 * MiB, 256 * KiB);
  XnRtAliasPlacement pb;
  assert(xnRtAliasPlace(&pool, &tb, rb, 1u, 0ull, &pb) == 1);
  assert(pb.heap_id == pa.heap_id && pb.reused_heap == 1u && pb.offset == 0ull);

  // C: 7 MiB over phys pages [128..256) with 1 MiB alignment.
  // C aliases A (100% of C), does NOT alias B (0% overlap) -> MUST NOT overlap B [0..8M), MUST start at 8 MiB!
  XnRtAliasRun rc[] = { { 128 * PG, 256 * PG } };
  XnRtAliasTexInfo tc = make_rt(0x8300000000ull, 8 * MiB, 7 * MiB, 1 * MiB);
  XnRtAliasPlacement pc;
  assert(xnRtAliasPlace(&pool, &tc, rc, 1u, 0ull, &pc) == 1);
  assert(pc.heap_id == pa.heap_id && pc.reused_heap == 1u);
  assert(pc.offset == 8 * MiB);
  assert((pc.offset % (1 * MiB)) == 0ull);

  // D: 16 MiB over phys pages [0..256) (exact alias of A, overlaps B and C by 100% of B & C -> aliases ALL!)
  XnRtAliasTexInfo td = make_rt(0x8400000000ull, 16 * MiB, 16 * MiB, 64 * KiB);
  XnRtAliasPlacement pd;
  assert(xnRtAliasPlace(&pool, &td, ra, 1u, 0ull, &pd) == 1);
  assert(pd.heap_id == pa.heap_id && pd.reused_heap == 1u && pd.offset == 0ull);

  // Total: 47 MiB standalone packed into ONE 16 MiB heap = 31 MiB saved!
  assert(pool.stats.live_heaps == 1ull);
  assert(pool.stats.live_textures == 4ull);
  assert(pool.stats.live_standalone_bytes == 47 * MiB);
  assert(pool.stats.live_heap_bytes == 16 * MiB);
  assert(pool.stats.peak_saved_bytes == 31 * MiB);
  verify_pool_invariants(&pool, &mb);

  // Incompatible compat_class over the EXACT same physical pages MUST get its own heap!
  XnRtAliasTexInfo te = make_rt(0x8500000000ull, 16 * MiB, 16 * MiB, 64 * KiB);
  te.compat_class = 0x99u;
  XnRtAliasPlacement pe;
  assert(xnRtAliasPlace(&pool, &te, ra, 1u, 0ull, &pe) == 1);
  assert(pe.heap_id != pa.heap_id && pe.reused_heap == 0u);
  assert(pool.stats.live_heaps == 2ull);
  verify_pool_invariants(&pool, &mb);

  xnRtAliasPoolDestroy(&pool);
  assert(mb.live_heaps == 0ull && mb.live_bytes == 0ull);
}

static void test_overflow_cancel_and_failures(void) {
  MockBackend mb = {0};
  XnRtAliasPool pool;
  XnRtAliasConfig cfg = xnRtAliasConfigParse("1");
  XnRtAliasBackend be = { &mb, mock_alloc, mock_free };
  xnRtAliasPoolInit(&pool, cfg, be);

  // 1. Place small 4 MiB RT first -> 4 MiB heap H1.
  XnRtAliasRun r1[] = { { 0 * PG, 64 * PG } };
  XnRtAliasTexInfo t1 = make_rt(0x8100000000ull, 4 * MiB, 4 * MiB, 64 * KiB);
  XnRtAliasPlacement p1;
  assert(xnRtAliasPlace(&pool, &t1, r1, 1u, 0ull, &p1) == 1);

  // 2. Place larger 12 MiB RT aliasing r1 -> overflows H1 (4 MiB), cleanly allocates H2 (12 MiB).
  XnRtAliasRun r2[] = { { 0 * PG, 192 * PG } };
  XnRtAliasTexInfo t2 = make_rt(0x8200000000ull, 12 * MiB, 12 * MiB, 64 * KiB);
  XnRtAliasPlacement p2;
  assert(xnRtAliasPlace(&pool, &t2, r2, 1u, 0ull, &p2) == 1);
  assert(p2.heap_id != p1.heap_id && p2.reused_heap == 0u && p2.heap_size == 12 * MiB);
  assert(pool.stats.overflow_new_heap == 1ull);

  // 3. Backend alloc_heap failure -> graceful fallback (returns 0, increments heap_alloc_fail).
  mb.fail_next = 1;
  XnRtAliasRun r3[] = { { 500 * PG, 564 * PG } };
  XnRtAliasTexInfo t3 = make_rt(0x8300000000ull, 4 * MiB, 4 * MiB, 64 * KiB);
  XnRtAliasPlacement p3;
  assert(xnRtAliasPlace(&pool, &t3, r3, 1u, 0ull, &p3) == 0);
  assert(pool.stats.fallbacks[XN_RTA_FB_HEAP_ALLOC_FAIL] == 1ull);

  // 4. CancelPlacement after a new heap -> immediately frees empty heap & reverses stats.
  assert(xnRtAliasPlace(&pool, &t3, r3, 1u, 0ull, &p3) == 1);
  assert(pool.stats.live_heaps == 3ull && pool.stats.live_textures == 3ull);
  xnRtAliasCancelPlacement(&pool, p3.heap_id, p3.slot_id, p3.reused_heap);
  assert(pool.stats.live_heaps == 2ull && pool.stats.live_textures == 2ull);
  assert(pool.stats.fallbacks[XN_RTA_FB_TEX_ALLOC_FAIL] == 1ull);
  verify_pool_invariants(&pool, &mb);

  // 5. Ineligible inputs: too small (< 1 MiB), SharedLinear, non-pow2 align, unbacked.
  XnRtAliasTexInfo tsmall = make_rt(0x8400000000ull, 512 * KiB, 512 * KiB, 64 * KiB);
  assert(xnRtAliasPlace(&pool, &tsmall, r1, 1u, 0ull, &p3) == 0);
  assert(pool.stats.fallbacks[XN_RTA_FB_TOO_SMALL] == 1ull);

  XnRtAliasTexInfo tsl = t1; tsl.is_shared_lin = 1u;
  assert(xnRtAliasPlace(&pool, &tsl, r1, 1u, 0ull, &p3) == 0);
  XnRtAliasTexInfo tbadalign = t1; tbadalign.metal_align = 48 * KiB;
  assert(xnRtAliasPlace(&pool, &tbadalign, r1, 1u, 0ull, &p3) == 0);
  assert(pool.stats.fallbacks[XN_RTA_FB_INELIGIBLE] == 2ull);

  assert(xnRtAliasPlace(&pool, &t1, NULL, 0u, 0ull, &p3) == 0);
  assert(pool.stats.fallbacks[XN_RTA_FB_UNBACKED] == 1ull);

  xnRtAliasPoolDestroy(&pool);
  assert(mb.live_heaps == 0ull && mb.live_bytes == 0ull);
}

static void test_tombstone_multigen_reuse_and_retirement(void) {
  MockBackend mb = {0};
  XnRtAliasPool pool;
  XnRtAliasConfig cfg = xnRtAliasConfigParse("1");
  XnRtAliasBackend be = { &mb, mock_alloc, mock_free };
  xnRtAliasPoolInit(&pool, cfg, be);

  // Place A (16 MiB, [0..256)) and B (8 MiB, [0..128)) in heap H1 (16 MiB).
  XnRtAliasRun ra[] = { { 0 * PG, 256 * PG } };
  XnRtAliasRun rb[] = { { 0 * PG, 128 * PG } };
  XnRtAliasRun rc[] = { { 128 * PG, 256 * PG } };
  XnRtAliasTexInfo ta = make_rt(0x8100000000ull, 16 * MiB, 16 * MiB, 64 * KiB);
  XnRtAliasTexInfo tb = make_rt(0x8200000000ull, 8 * MiB, 8 * MiB, 64 * KiB);
  XnRtAliasTexInfo tc = make_rt(0x8300000000ull, 8 * MiB, 8 * MiB, 64 * KiB);
  XnRtAliasPlacement pa, pb, pc;

  assert(xnRtAliasPlace(&pool, &ta, ra, 1u, 10ull, &pa) == 1);
  assert(xnRtAliasPlace(&pool, &tb, rb, 1u, 10ull, &pb) == 1);
  assert(pb.heap_id == pa.heap_id && pb.offset == 0ull);

  // Release B at retire_ticket=50 while GPU ended_ticket=20 -> B becomes a TOMBSTONE!
  xnRtAliasRelease(&pool, pb.heap_id, pb.slot_id, 50ull, 20ull);
  assert(pool.stats.live_textures == 1ull);
  assert(pool.stats.tombstones_reclaimed == 0ull);

  // Place C (8 MiB, [128..256) - disjoint from B!) at ended_ticket=30 (< 50):
  // B's tombstone MUST STILL BLOCK [0..8M), so C MUST land at 8 MiB!
  assert(xnRtAliasPlace(&pool, &tc, rc, 1u, 30ull, &pc) == 1);
  assert(pc.heap_id == pa.heap_id && pc.offset == 8 * MiB);
  verify_pool_invariants(&pool, &mb);

  // Advance GPU to ended_ticket=50 -> B's tombstone is reclaimed!
  // Now place D (8 MiB, [128..256), aliases A & C) -> offset 0 is NOW free and reusable!
  XnRtAliasTexInfo td = make_rt(0x8400000000ull, 8 * MiB, 8 * MiB, 64 * KiB);
  XnRtAliasPlacement pd;
  assert(xnRtAliasPlace(&pool, &td, rc, 1u, 50ull, &pd) == 1);
  assert(pool.stats.tombstones_reclaimed == 1ull);
  assert(pd.heap_id == pa.heap_id && pd.offset == 0ull);
  verify_pool_invariants(&pool, &mb);

  // Release A, C, D at retire_ticket=100 while ended=60 -> heap MUST stay alive until ended >= 100!
  xnRtAliasRelease(&pool, pa.heap_id, pa.slot_id, 100ull, 60ull);
  xnRtAliasRelease(&pool, pc.heap_id, pc.slot_id, 100ull, 60ull);
  xnRtAliasRelease(&pool, pd.heap_id, pd.slot_id, 100ull, 60ull);
  assert(pool.stats.live_textures == 0ull);
  assert(pool.stats.live_heaps == 1ull && mb.live_heaps == 1ull);

  // Still not retired at ended=99.
  assert(xnRtAliasDrainRetired(&pool, 99ull) == 0u);
  assert(pool.stats.live_heaps == 1ull && mb.live_heaps == 1ull);

  // Retired at ended=100 -> heap freed cleanly!
  assert(xnRtAliasDrainRetired(&pool, 100ull) == 1u);
  assert(pool.stats.live_heaps == 0ull && mb.live_heaps == 0ull && mb.free_calls == 1ull);

  // Verify UINT64_MAX (young/kept GPU object) pins heap until explicit shutdown drain!
  assert(xnRtAliasPlace(&pool, &ta, ra, 1u, 100ull, &pa) == 1);
  xnRtAliasRelease(&pool, pa.heap_id, pa.slot_id, UINT64_MAX, 1000000ull);
  assert(pool.stats.live_heaps == 1ull && mb.live_heaps == 1ull);
  xnRtAliasPoolDestroy(&pool);
  assert(mb.live_heaps == 0ull && mb.live_bytes == 0ull);
}

static void test_stats_text(void) {
  MockBackend mb = {0};
  XnRtAliasPool pool;
  XnRtAliasConfig cfg = xnRtAliasConfigParse("1");
  XnRtAliasBackend be = { &mb, mock_alloc, mock_free };
  xnRtAliasPoolInit(&pool, cfg, be);

  // Telemetry formatting sanity check.
  xnRtAliasNoteUpgradeDetach(&pool);
  char buf[512];
  int n = xnRtAliasFormatStats(&pool, "unit", buf, sizeof buf);
  assert(n > 0 && strstr(buf, "[RT_ALIAS_SHARE] unit:") != NULL);
  assert(strstr(buf, "upg_detach=1") != NULL);

  xnRtAliasPoolDestroy(&pool);
  assert(mb.live_heaps == 0ull);
}

static void test_stress_256_textures(void) {
  MockBackend mb = {0};
  mb.round_up_to = 64 * KiB;
  XnRtAliasPool pool;
  XnRtAliasConfig cfg = xnRtAliasConfigParse("1");
  XnRtAliasBackend be = { &mb, mock_alloc, mock_free };
  xnRtAliasPoolInit(&pool, cfg, be);

  typedef struct {
    int active;
    uint64_t heap_id;
    uint32_t slot_id;
  } LiveEntry;
  LiveEntry entries[256];
  memset(entries, 0, sizeof entries);

  uint64_t rng = 0x9e3779b97f4a7c15ull;
  uint64_t ticket = 1ull;
  static const uint64_t aligns[4] = { 4 * KiB, 64 * KiB, 256 * KiB, 1 * MiB };

  // 12 physical pools (each 256 pages = 16 MiB); place 256 textures (mix of full 16M, half 8M, quarter 4M,
  // and scattered multi-run spans) with interleaved releases and ticket advancement.
  for (uint32_t i = 0u; i < 256u; ++i) {
    rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
    uint32_t group = (uint32_t)(rng % 12u);
    uint32_t shape = (uint32_t)((rng >> 8) % 4u);
    uint64_t align = aligns[(rng >> 16) % 4u];
    uint64_t base_pg = (uint64_t)group * 256ull;

    XnRtAliasRun runs[2];
    uint32_t nruns = 1u;
    uint64_t msz = 16 * MiB;
    if (shape == 0u) {
      runs[0] = (XnRtAliasRun){ base_pg * PG, (base_pg + 256ull) * PG };
      msz = 16 * MiB;
    } else if (shape == 1u) {
      uint64_t half = ((rng >> 20) & 1u) * 128ull;
      runs[0] = (XnRtAliasRun){ (base_pg + half) * PG, (base_pg + half + 128ull) * PG };
      msz = 8 * MiB;
    } else if (shape == 2u) {
      uint64_t q = ((rng >> 20) & 3u) * 64ull;
      runs[0] = (XnRtAliasRun){ (base_pg + q) * PG, (base_pg + q + 64ull) * PG };
      msz = 4 * MiB;
    } else {
      // 2-run split span inside the group.
      runs[0] = (XnRtAliasRun){ (base_pg + 0ull) * PG, (base_pg + 64ull) * PG };
      runs[1] = (XnRtAliasRun){ (base_pg + 128ull) * PG, (base_pg + 192ull) * PG };
      nruns = 2u;
      msz = 8 * MiB;
    }

    XnRtAliasTexInfo ti = make_rt(0x8100000000ull + (uint64_t)i * 0x2000000ull, msz, msz, align);
    XnRtAliasPlacement pl;
    assert(xnRtAliasPlace(&pool, &ti, runs, nruns, ticket, &pl) == 1);
    assert((pl.offset % align) == 0ull);
    assert(pl.offset + msz <= pl.heap_size);
    entries[i] = (LiveEntry){ 1, pl.heap_id, pl.slot_id };

    // Periodically release an older texture with a future retire_ticket.
    if (i >= 16u && (i % 3u) == 0u) {
      uint32_t victim = i - 16u;
      if (entries[victim].active) {
        xnRtAliasRelease(&pool, entries[victim].heap_id, entries[victim].slot_id, ticket + 5ull, ticket);
        entries[victim].active = 0;
      }
    }
    ticket++;
    if ((i % 16u) == 0u) verify_pool_invariants(&pool, &mb);
  }
  verify_pool_invariants(&pool, &mb);
  // Significant savings MUST be achieved across 256 textures over 12 physical groups!
  assert(pool.stats.placed_reused > 150ull);
  assert(pool.stats.peak_saved_bytes > 500 * MiB);

  char summary[512];
  xnRtAliasFormatStats(&pool, "stress256", summary, sizeof summary);
  printf("%s\n", summary);

  // Release all remaining textures and advance GPU frontier -> every single heap MUST retire cleanly!
  for (uint32_t i = 0u; i < 256u; ++i) {
    if (entries[i].active) {
      xnRtAliasRelease(&pool, entries[i].heap_id, entries[i].slot_id, ticket + 10ull, ticket);
      entries[i].active = 0;
    }
  }
  xnRtAliasDrainRetired(&pool, ticket + 10ull);
  verify_pool_invariants(&pool, &mb);
  assert(pool.stats.live_textures == 0ull);
  assert(pool.stats.live_heaps == 0ull);
  assert(mb.live_heaps == 0ull && mb.live_bytes == 0ull);
  assert(mb.alloc_calls == mb.free_calls);

  xnRtAliasPoolDestroy(&pool);
}

static void test_in_pool_usage_upgrades(void) {
  MockBackend mb = {0};
  XnRtAliasPool pool;
  XnRtAliasConfig cfg = xnRtAliasConfigParse("1");
  XnRtAliasBackend be = { &mb, mock_alloc, mock_free };
  xnRtAliasPoolInit(&pool, cfg, be);

  XnRtAliasRun runs[] = { { 100 * PG, 356 * PG } }; // 16 MiB
  XnRtAliasPlacement pl[4];
  for (int i = 0; i < 4; ++i) {
    XnRtAliasTexInfo ti = make_rt(0x8100000000ull + (uint64_t)i * 0x10000000ull, 16 * MiB, 16 * MiB, 64 * KiB);
    assert(xnRtAliasPlace(&pool, &ti, runs, 1u, 1ull, &pl[i]) == 1);
    assert(pl[i].offset == 0ull);
  }
  assert(pool.stats.live_heaps == 1ull);
  assert(pool.stats.live_textures == 4ull);
  assert(pool.stats.live_standalone_bytes == 64 * MiB);
  assert(pool.stats.peak_saved_bytes == 48 * MiB);
  verify_pool_invariants(&pool, &mb);

  // 1. Virgin (!needs_copy -> allow_overlap_old=1) in-place upgrades for ALL 4 aliased RTs:
  //    Simulates lazy UAV rights, where CreateUnorderedAccessView immediately adds ShaderWrite!
  XnRtAliasPlacement up1[4];
  for (int i = 0; i < 4; ++i) {
    assert(xnRtAliasUpgradeSlot(&pool, pl[i].heap_id, pl[i].slot_id, 16 * MiB, 64 * KiB, 0x22u,
                                /*allow_overlap_old=*/1, 1ull, &up1[i]) == 1);
    assert(up1[i].heap_id == pl[i].heap_id);
    assert(up1[i].offset == 0ull);
    assert(up1[i].reused_heap == 1u);
    assert(up1[i].overlaps_old == 1u);
    xnRtAliasCommitUpgrade(&pool, pl[i].heap_id, pl[i].slot_id, up1[i].overlaps_old);
    verify_pool_invariants(&pool, &mb);
  }
  assert(pool.stats.live_heaps == 1ull);
  assert(pool.stats.live_textures == 4ull);
  assert(pool.stats.live_standalone_bytes == 64 * MiB);
  assert(pool.stats.peak_saved_bytes == 48 * MiB); // NO false inflation from self-upgrade!
  assert(pool.stats.upgrades_in_place == 4ull);
  assert(pool.stats.upgrades_relocated == 0ull);
  assert(pool.stats.upgrades_detached == 0ull);

  // Release old pinned upgrade tombstones after queued ticket 2 completes:
  for (int i = 0; i < 4; ++i) {
    xnRtAliasRelease(&pool, pl[i].heap_id, pl[i].slot_id, 2ull, 2ull);
  }
  assert(pool.stats.tombstones_reclaimed == 4ull);
  assert(pool.stats.live_heaps == 1ull);
  assert(pool.stats.live_textures == 4ull);
  verify_pool_invariants(&pool, &mb);

  // 2. GPU-used (needs_copy=1 -> allow_overlap_old=0) non-overlapping relocation for ALL 4 RTs:
  //    RT 0 allocates a 2nd heap H2 (16 MiB) strictly disjoint from old slot in H1;
  //    RTs 1, 2, 3 ALL pack into H2 at offset 0 (0 extra heaps, strictly disjoint from H1!);
  //    once H1's old slots retire, H1 is freed -> back to ONE 16 MiB heap saving 48 MiB!
  XnRtAliasPlacement up2[4];
  for (int i = 0; i < 4; ++i) {
    assert(xnRtAliasUpgradeSlot(&pool, up1[i].heap_id, up1[i].slot_id, 16 * MiB, 64 * KiB, 0x22u,
                                /*allow_overlap_old=*/0, 2ull, &up2[i]) == 1);
    assert(up2[i].heap_id != up1[i].heap_id); // strictly non-overlapping with oldTex in H1!
    assert(up2[i].overlaps_old == 0u);
    assert(up2[i].offset == 0ull);
    if (i == 0) {
      assert(up2[i].reused_heap == 0u);
    } else {
      assert(up2[i].heap_id == up2[0].heap_id);
      assert(up2[i].reused_heap == 1u);
    }
    xnRtAliasCommitUpgrade(&pool, up1[i].heap_id, up1[i].slot_id, up2[i].overlaps_old);
    verify_pool_invariants(&pool, &mb);
  }
  assert(pool.stats.live_heaps == 2ull); // H1 (4 tombstones) + H2 (4 live upgraded)
  assert(pool.stats.upgrades_relocated == 4ull);
  assert(pool.stats.upgrades_detached == 0ull);

  // Retire all 4 old slots from H1 at ticket 5 -> H1 MUST retire immediately!
  for (int i = 0; i < 4; ++i) {
    xnRtAliasRelease(&pool, up1[i].heap_id, up1[i].slot_id, 5ull, 5ull);
  }
  assert(pool.stats.live_heaps == 1ull);
  assert(pool.stats.heaps_retired == 1ull);
  assert(pool.stats.live_textures == 4ull);
  assert(pool.stats.live_standalone_bytes == 64 * MiB);
  assert(pool.stats.live_heap_bytes == 16 * MiB);
  verify_pool_invariants(&pool, &mb);

  // 3. Cancel uncommitted upgrade: MUST leave pool stats & heaps untouched!
  {
    const uint64_t h_before = pool.stats.live_heaps;
    const uint64_t t_before = pool.stats.live_textures;
    const uint64_t pt_before = pool.stats.placed_total;
    const uint64_t pr_before = pool.stats.placed_reused;
    XnRtAliasPlacement tmp;
    assert(xnRtAliasUpgradeSlot(&pool, up2[0].heap_id, up2[0].slot_id, 16 * MiB, 64 * KiB, 0x22u,
                                /*allow_overlap_old=*/0, 5ull, &tmp) == 1);
    assert(pool.stats.live_heaps == h_before + 1ull);
    xnRtAliasCancelUpgrade(&pool, tmp.heap_id, tmp.slot_id);
    assert(pool.stats.live_heaps == h_before);
    assert(pool.stats.live_textures == t_before);
    assert(pool.stats.placed_total == pt_before);
    assert(pool.stats.placed_reused == pr_before);
    verify_pool_invariants(&pool, &mb);
  }

  // 4. Sub-heap non-overlapping relocation inside SAME heap (8 MiB RT inside 16 MiB heap)!
  //    Plus stacked-upgrade tombstone protection (cannot overlap pinned tombstone either!).
  {
    XnRtAliasRun half_runs[] = { { 100 * PG, 228 * PG } }; // 8 MiB overlapping H2's 16 MiB span
    XnRtAliasTexInfo th = make_rt(0x8900000000ull, 8 * MiB, 8 * MiB, 64 * KiB);
    XnRtAliasPlacement ph;
    assert(xnRtAliasPlace(&pool, &th, half_runs, 1u, 5ull, &ph) == 1);
    assert(ph.heap_id == up2[0].heap_id && ph.offset == 0ull);
    // Upgrade with allow_overlap_old=0 -> MUST fit at 8 MiB inside the SAME 16 MiB heap H2!
    XnRtAliasPlacement ph2;
    assert(xnRtAliasUpgradeSlot(&pool, ph.heap_id, ph.slot_id, 8 * MiB, 64 * KiB, 0x22u,
                                /*allow_overlap_old=*/0, 5ull, &ph2) == 1);
    assert(ph2.heap_id == ph.heap_id);
    assert(ph2.offset == 8 * MiB);
    assert(ph2.overlaps_old == 0u);
    xnRtAliasCommitUpgrade(&pool, ph.heap_id, ph.slot_id, ph2.overlaps_old);
    verify_pool_invariants(&pool, &mb);

    // Stacked upgrade BEFORE ph's tombstone [0, 8 MiB) retires:
    // ph2 is at [8 MiB, 16 MiB) and ph tombstone is at [0, 8 MiB) -> allow_overlap_old=0 MUST NOT
    // overlap EITHER [0, 8 MiB) OR [8 MiB, 16 MiB), so it MUST relocate to a fresh heap!
    XnRtAliasPlacement ph3;
    assert(xnRtAliasUpgradeSlot(&pool, ph2.heap_id, ph2.slot_id, 8 * MiB, 64 * KiB, 0x22u,
                                /*allow_overlap_old=*/0, 5ull, &ph3) == 1);
    assert(ph3.heap_id != ph.heap_id);
    assert(ph3.overlaps_old == 0u);
    xnRtAliasCommitUpgrade(&pool, ph2.heap_id, ph2.slot_id, ph3.overlaps_old);
    verify_pool_invariants(&pool, &mb);

    // Clean up all textures & verify every heap retires cleanly.
    xnRtAliasRelease(&pool, ph.heap_id, ph.slot_id, 10ull, 10ull);
    xnRtAliasRelease(&pool, ph2.heap_id, ph2.slot_id, 10ull, 10ull);
    xnRtAliasRelease(&pool, ph3.heap_id, ph3.slot_id, 10ull, 10ull);
  }
  for (int i = 0; i < 4; ++i) {
    xnRtAliasRelease(&pool, up2[i].heap_id, up2[i].slot_id, 10ull, 10ull);
  }
  verify_pool_invariants(&pool, &mb);
  assert(pool.stats.live_textures == 0ull);
  assert(pool.stats.live_heaps == 0ull);
  assert(mb.live_heaps == 0ull && mb.live_bytes == 0ull);
  assert(mb.alloc_calls == mb.free_calls);

  xnRtAliasPoolDestroy(&pool);
}

static void test_shared_heap_ref_and_tracker(void) {
  MockBackend mb = {0};
  XnRtAliasPool pool;
  XnRtAliasConfig cfg = xnRtAliasConfigParse("1");
  XnRtAliasBackend be = { &mb, mock_alloc, mock_free };
  xnRtAliasPoolInit(&pool, cfg, be);

  // 1. Singleton heap (1 texture A): MUST NOT be marked shared!
  XnRtAliasRun ra[] = { { 0 * PG, 256 * PG } };
  XnRtAliasTexInfo ta = make_rt(0x8100000000ull, 16 * MiB, 16 * MiB, 64 * KiB);
  XnRtAliasPlacement pa;
  assert(xnRtAliasPlace(&pool, &ta, ra, 1u, 10ull, &pa) == 1);
  assert(pa.heap_ref != NULL);
  xnRtAliasHeapRefRetain(pa.heap_ref);
  assert(pa.became_shared == 0u);
  assert(xnRtAliasHeapRefIsShared(pa.heap_ref) == 0);
  assert(xnRtAliasHeapIsShared(&pool, pa.heap_id) == 0);
  assert(pool.stats.shared_heaps == 0ull);
  verify_pool_invariants(&pool, &mb);

  // 2. Second overlapping texture B lands in same heap -> transitions singleton -> shared!
  XnRtAliasTexInfo tb = make_rt(0x8200000000ull, 16 * MiB, 16 * MiB, 64 * KiB);
  XnRtAliasPlacement pb;
  assert(xnRtAliasPlace(&pool, &tb, ra, 1u, 10ull, &pb) == 1);
  assert(pb.heap_id == pa.heap_id);
  assert(pb.heap_ref == pa.heap_ref);
  xnRtAliasHeapRefRetain(pb.heap_ref);
  assert(pb.became_shared == 1u);
  assert(xnRtAliasHeapRefIsShared(pa.heap_ref) == 1);
  assert(xnRtAliasHeapRefIsShared(pb.heap_ref) == 1);
  assert(xnRtAliasHeapIsShared(&pool, pa.heap_id) == 1);
  assert(pool.stats.shared_heaps == 1ull);
  verify_pool_invariants(&pool, &mb);

  // 3. Negative control: releasing A with unretired GPU tombstone (retire=50 > ended=20) MUST keep heap shared!
  xnRtAliasRelease(&pool, pa.heap_id, pa.slot_id, 50ull, 20ull);
  assert(xnRtAliasHeapRefIsShared(pb.heap_ref) == 1);
  assert(pool.stats.shared_heaps == 1ull);
  verify_pool_invariants(&pool, &mb);

  // 4. Once A's GPU work retires (ended=50), tombstone is reclaimed -> B is alone again -> singleton!
  assert(xnRtAliasDrainRetired(&pool, 50ull) == 0u);
  assert(xnRtAliasHeapRefIsShared(pb.heap_ref) == 0);
  assert(xnRtAliasHeapIsShared(&pool, pb.heap_id) == 0);
  assert(pool.stats.shared_heaps == 0ull);
  verify_pool_invariants(&pool, &mb);

  // 5. Retiring B frees the heap while external heap_ref holds remain valid (0 UAF under ASan).
  xnRtAliasRelease(&pool, pb.heap_id, pb.slot_id, 60ull, 60ull);
  assert(pool.stats.live_heaps == 0ull);
  assert(xnRtAliasHeapRefIsShared(pa.heap_ref) == 0);
  xnRtAliasHeapRefRelease(pa.heap_ref);
  xnRtAliasHeapRefRelease(pb.heap_ref);
  xnRtAliasPoolDestroy(&pool);
  assert(mb.live_heaps == 0ull && mb.live_bytes == 0ull);

  // 6. Per-heap cross-texture tracker (XnRtAliasTracker) exact semantics & fail-closed overflow.
  const uint64_t ST_REND = 0x3ull;
  const uint64_t ST_DISP = 0x4ull;
  XnRtAliasTracker tr;
  xnRtAliasTrackReset(&tr);
  assert(xnRtAliasTrackHasAny(&tr) == 0);

  // Write slot 1 in heap 10 via Render.
  assert(xnRtAliasTrackWrite(&tr, 10ull, 1u, 0ull, ST_REND) == 0);
  XnRtAliasConflict c;
  // Same texture (heap 10, slot 1) -> ZERO conflict!
  assert(xnRtAliasTrackCheckConflict(&tr, 10ull, 1u, &c) == 0);
  // Unrelated heap (heap 20, slot 1) -> ZERO conflict!
  assert(xnRtAliasTrackCheckConflict(&tr, 20ull, 1u, &c) == 0);
  // DIFFERENT texture in SAME heap (heap 10, slot 2) -> MUST conflict on ST_REND!
  assert(xnRtAliasTrackCheckConflict(&tr, 10ull, 2u, &c) == 1);
  assert(c.prev_render == ST_REND && c.prev_disp == ST_REND && c.prev_blit == ST_REND);
  assert(c.enc_disp == 0ull && c.enc_blit == 0ull && c.enc_render == 0ull);

  // Flush Render with VIS -> clears prev_render, leaves prev_disp/prev_blit intact!
  xnRtAliasTrackClearPrevRender(&tr, ST_REND);
  assert(xnRtAliasTrackCheckConflict(&tr, 10ull, 2u, &c) == 1);
  assert(c.prev_render == 0ull && c.prev_disp == ST_REND && c.prev_blit == ST_REND);

  // Now Render writes slot 2 in heap 10:
  //   - Render domain was clean -> fresh slot_render = 2 (same-slot Render access to slot 2 has NO conflict!)
  //   - Disp/Blit domains still had unflushed slot 1 -> wildcard slot_disp = 0, slot_blit = 0!
  assert(xnRtAliasTrackWrite(&tr, 10ull, 2u, 0ull, ST_REND) == 0);
  assert(xnRtAliasTrackCheckConflict(&tr, 10ull, 2u, &c) == 1);
  assert(c.prev_render == 0ull); // Render-to-Render on SAME slot 2: ZERO conflict!
  assert(c.prev_disp == ST_REND && c.prev_blit == ST_REND); // Disp/Blit still saw unflushed slot 1 -> MUST conflict!

  // Flush Disp and Blit -> clears wildcard; now slot 2 is clean for Disp/Blit too!
  xnRtAliasTrackClearPrevDisp(&tr, ST_REND);
  xnRtAliasTrackClearPrevBlit(&tr, ST_REND);
  assert(xnRtAliasTrackCheckConflict(&tr, 10ull, 2u, &c) == 0);
  assert(xnRtAliasTrackCheckConflict(&tr, 10ull, 1u, &c) == 1); // slot 1 != slot 2 on Render!
  assert(c.prev_render == ST_REND && c.prev_disp == 0ull && c.prev_blit == 0ull);

  // Intra-encoder Compute write + shut() folding into prev_*.
  assert(xnRtAliasTrackWrite(&tr, 10ull, 3u, ST_DISP, 0ull) == 0);
  // Multi-writer on Render (slot 2 + slot 3 without flush) -> wildcard on Render, single slot 3 on Disp.
  assert(xnRtAliasTrackCheckConflict(&tr, 10ull, 3u, &c) == 1);
  assert(c.enc_disp == 0ull && c.prev_disp == 0ull); // Disp only saw slot 3!
  assert(c.enc_render == ST_DISP && c.prev_render == ST_REND); // Render had slot 2 + slot 3 -> wildcard!
  xnRtAliasTrackOnShut(&tr);
  assert(xnRtAliasTrackCheckConflict(&tr, 10ull, 4u, &c) == 1);
  assert(c.enc_disp == 0ull && c.prev_disp == ST_DISP);

  // Global wildcard writer (heap_id = 0) conflicts with ANY shared heap!
  xnRtAliasTrackReset(&tr);
  assert(xnRtAliasTrackWrite(&tr, 0ull, 0u, ST_DISP, 0ull) == 0);
  assert(xnRtAliasTrackCheckConflict(&tr, 999ull, 7u, &c) == 1);
  assert(c.enc_disp == ST_DISP && c.enc_blit == ST_DISP && c.enc_render == ST_DISP);

  // Table overflow (> XN_RTA_TRACK_CAP) MUST return 1 (fail-closed signal).
  xnRtAliasTrackReset(&tr);
  for (uint32_t i = 1u; i <= XN_RTA_TRACK_CAP; ++i) {
    assert(xnRtAliasTrackWrite(&tr, (uint64_t)i, 1u, ST_DISP, 0ull) == 0);
  }
  assert(xnRtAliasTrackWrite(&tr, (uint64_t)(XN_RTA_TRACK_CAP + 1u), 1u, ST_DISP, 0ull) == 1);
  // Existing heap still updates cleanly even at full capacity:
  assert(xnRtAliasTrackWrite(&tr, 1ull, 2u, ST_DISP, 0ull) == 0);
  assert(xnRtAliasTrackCheckConflict(&tr, 1ull, 2u, &c) == 1);
  assert(c.enc_disp == ST_DISP);
}

int main(void) {
  test_config_parsing();
  test_physical_runs_and_overlap();
  test_three_way_partial_overlap_and_alignment();
  test_overflow_cancel_and_failures();
  test_tombstone_multigen_reuse_and_retirement();
  test_stats_text();
  test_stress_256_textures();
  test_in_pool_usage_upgrades();
  test_shared_heap_ref_and_tracker();
  printf("test_rt_alias: ALL PASSED\n");
  return 0;
}
