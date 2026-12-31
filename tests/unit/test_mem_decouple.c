// Pages that only the CPU needs move from GPU memory to host memory and back (XNATIVE_MEM_DECOUPLE), CPU only: 1. MemSlabPool alone: size classes and
// contiguous runs (slabs of 4 to 64 MiB). 2. A slab is never given back while gpu_refs > 0, pins > 0 or its last edit has not passed. 3. A real 64
// KiB page moves with all its CPU addresses (memMigrateAliasesHost), its bytes and the PROT_READ / PROT_RW / PROT_NONE of each 16 KiB kept. 5. With
// the switch at 0, or NULL, nothing happens.
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include "mem.h"


static int g_pass, g_fail;
#define CHECK(c, ...) do {                                                                 \
  if (c) { g_pass++; }                                                                     \
  else {                                                                                   \
    g_fail++;                                                                              \
    fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);                                   \
    fprintf(stderr, __VA_ARGS__);                                                          \
    fputc('\n', stderr);                                                                   \
  }                                                                                        \
} while (0)

// 1 and 2: MemSlabPool, and when a slab goes back
typedef struct {
  uint32_t created;
  uint32_t destroyed;
  uint64_t frontier;
} MockSlabCtx;

static int mock_slab_create(void *ctx, uint32_t slab_idx, uint32_t cap_pages,
                            void **heap_out, void **dense_out, char **base_out) {
  (void)slab_idx;
  MockSlabCtx *mc = (MockSlabCtx *)ctx;
  size_t bytes = (size_t)cap_pages * MEM_PAGE;
  void *p = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
  if (p == MAP_FAILED) return 0;
  mc->created++;
  *heap_out = (void *)(uintptr_t)(0x1000u + mc->created);
  *dense_out = (void *)(uintptr_t)(0x2000u + mc->created);
  *base_out = (char *)p;
  return 1;
}
static void mock_slab_destroy(void *ctx, uint32_t slab_idx, MemSlab *sl) {
  (void)slab_idx;
  MockSlabCtx *mc = (MockSlabCtx *)ctx;
  if (sl->base) munmap(sl->base, (size_t)sl->cap_pages * MEM_PAGE);
  mc->destroyed++;
}
static int mock_is_past(void *ctx, uint64_t edit) {
  MockSlabCtx *mc = (MockSlabCtx *)ctx;
  return !edit || mc->frontier >= edit;
}

static void test_slab_pool_alloc_and_r3_contiguity(void) {
  MockSlabCtx mc = {0};
  MemSlabPool pool = {0};
  CHECK(memSlabPoolInit(&pool, 256u, 64u, mock_slab_create, mock_slab_destroy, &mc), "pool init");

  // Pack small runs (1 + 5 + 16 + 42 = 64 pages) into a single 4 MiB default slab.
  uint32_t s0 = 0, t0 = 0, s1 = 0, t1 = 0, s2 = 0, t2 = 0, s3 = 0, t3 = 0;
  CHECK(memSlabPoolAllocRun(&pool, 1u, &s0, &t0) && s0 == 0u && t0 == 0u, "run 1");
  CHECK(memSlabPoolAllocRun(&pool, 5u, &s1, &t1) && s1 == 0u && t1 == 1u, "run 5");
  CHECK(memSlabPoolAllocRun(&pool, 16u, &s2, &t2) && s2 == 0u && t2 == 6u, "run 16");
  CHECK(memSlabPoolAllocRun(&pool, 42u, &s3, &t3) && s3 == 0u && t3 == 22u, "run 42");
  CHECK(pool.slabs_live == 1u && pool.slabs[0].gpu_refs == 64u, "slab 0 full (%u)", pool.slabs[0].gpu_refs);

  // Next 1-page run spawns slab 1 (4 MiB).
  uint32_t s4 = 0, t4 = 0;
  CHECK(memSlabPoolAllocRun(&pool, 1u, &s4, &t4) && s4 == 1u && t4 == 0u, "run spawns slab 1");
  CHECK(pool.slabs_live == 2u && pool.slabs[1].cap_pages == 64u, "slab 1 is 64p");

  // Large contiguous linear runs: 300p -> 512p slab (32 MiB); 700p -> 1024p slab (64 MiB).
  uint32_t sb = 0, tb = 0, sc = 0, tc = 0;
  CHECK(memSlabPoolAllocRun(&pool, 300u, &sb, &tb) && sb == 2u && tb == 0u && pool.slabs[sb].cap_pages == 512u,
        "300p -> 512p slab");
  CHECK(memSlabPoolAllocRun(&pool, 700u, &sc, &tc) && sc == 3u && tc == 0u && pool.slabs[sc].cap_pages == 1024u,
        "700p -> 1024p slab");

  // Small 1-page run must not pollute large 512p/1024p slabs (goes into slab 1 instead!).
  uint32_t s5 = 0, t5 = 0;
  CHECK(memSlabPoolAllocRun(&pool, 1u, &s5, &t5) && s5 == 1u && t5 == 1u,
        "small run isolates away from large slabs (got s=%u t=%u)", s5, t5);

  // Fragmentation & coalescing inside slab 0: free tiles 1..5 (5 tiles) + 6..10 (5 tiles) -> 10-tile contiguous run fits.
  for (uint32_t i = 1u; i < 6u; i++) CHECK(!memSlabPoolFreeSlot(&pool, (0u << MEM_SLAB_TILE_SHIFT) | i), "free 1..5");
  uint32_t sf = 0, tf = 0;
  CHECK(memSlabPoolAllocRun(&pool, 8u, &sf, &tf) && sf == 1u, "8p does not fit in 5p hole, uses slab 1");
  for (uint32_t i = 6u; i < 11u; i++) CHECK(!memSlabPoolFreeSlot(&pool, (0u << MEM_SLAB_TILE_SHIFT) | i), "free 6..10");
  CHECK(memSlabPoolAllocRun(&pool, 10u, &sf, &tf) && sf == 0u && tf == 1u,
        "10p coalesced hole in slab 0 (got s=%u t=%u)", sf, tf);

  memSlabPoolDestroy(&pool);
  CHECK(mc.created == mc.destroyed && mc.created == 4u, "all 4 slabs destroyed cleanly (%u/%u)", mc.created, mc.destroyed);
}

static void test_slab_pool_r1_reclamation_invariants(void) {
  MockSlabCtx mc = {.frontier = 100u};
  MemSlabPool pool = {0};
  CHECK(memSlabPoolInit(&pool, 64u, 64u, mock_slab_create, mock_slab_destroy, &mc), "pool init R1");

  uint32_t s = 0, t = 0;
  CHECK(memSlabPoolAllocRun(&pool, 2u, &s, &t) && s == 0u && t == 0u, "alloc 2 tiles");
  pool.slabs[s].edit = 50u;

  // R1a: gpu_refs > 0 -> never reap even if frontier >= edit.
  CHECK(!memSlabPoolCanReap(&pool.slabs[s], 1), "R1: gpu_refs=2 not reapable");
  CHECK(memSlabPoolReap(&pool, mock_is_past, &mc) == 0u, "R1: reap 0 while gpu_refs=2");

  // Free 1 tile: still gpu_refs == 1 -> never reap.
  CHECK(!memSlabPoolFreeSlot(&pool, (s << MEM_SLAB_TILE_SHIFT) | 0u), "free tile 0 -> not empty");
  CHECK(memSlabPoolReap(&pool, mock_is_past, &mc) == 0u, "R1: reap 0 while gpu_refs=1");

  // Pin slab (SharedLinear lease pin), then free last tile -> gpu_refs == 0, pins == 1 -> never reap.
  atomic_store_explicit(&pool.slabs[s].pins, 1u, memory_order_release);
  CHECK(memSlabPoolFreeSlot(&pool, (s << MEM_SLAB_TILE_SHIFT) | 1u), "free last tile -> reports empty");
  CHECK(!memSlabPoolCanReap(&pool.slabs[s], 1), "R1: pins=1 not reapable");
  CHECK(memSlabPoolReap(&pool, mock_is_past, &mc) == 0u, "R1: reap 0 while pins=1");

  // Release pin, but drop frontier below edit (49 < 50) -> !past(edit) -> never reap.
  atomic_store_explicit(&pool.slabs[s].pins, 0u, memory_order_release);
  mc.frontier = 49u;
  CHECK(!memSlabPoolCanReap(&pool.slabs[s], mock_is_past(&mc, pool.slabs[s].edit)), "R1: frontier 49 < edit 50");
  CHECK(memSlabPoolReap(&pool, mock_is_past, &mc) == 0u, "R1: reap 0 while !past(edit)");

  // Advance frontier to 50 == edit -> REAPS.
  mc.frontier = 50u;
  CHECK(memSlabPoolCanReap(&pool.slabs[s], mock_is_past(&mc, pool.slabs[s].edit)), "R1: now reapable");
  CHECK(memSlabPoolReap(&pool, mock_is_past, &mc) == 1u, "R1: reaped 1 slab");
  CHECK(pool.slabs_live == 0u && pool.bytes_live == 0u && pool.slabs_reclaimed == 1u && mc.destroyed == 1u,
        "R1: post-reap stats clean");

  memSlabPoolDestroy(&pool);
}

// 3: a real 64 KiB page moves under several CPU addresses
static vm_prot_t query_prot(uint64_t addr) {
  mach_vm_address_t a = addr;
  mach_vm_size_t sz = 0;
  vm_region_basic_info_data_64_t info;
  mach_msg_type_number_t cnt = VM_REGION_BASIC_INFO_COUNT_64;
  mach_port_t obj = MACH_PORT_NULL;
  kern_return_t kr = mach_vm_region(mach_task_self(), &a, &sz, VM_REGION_BASIC_INFO_64,
                                    (vm_region_info_t)&info, &cnt, &obj);
  if (obj != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), obj);
  return (kr == KERN_SUCCESS && a <= addr && addr < a + sz) ? info.protection : VM_PROT_NONE;
}

static void test_mach_vm_alias_migration_roundtrip(void) {
  uint8_t *host_buf = mmap(NULL, MEM_PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
  uint8_t *slab_buf = mmap(NULL, MEM_PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
  uint8_t *host_buf2 = mmap(NULL, MEM_PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
  CHECK(host_buf != MAP_FAILED && slab_buf != MAP_FAILED && host_buf2 != MAP_FAILED, "mmap 3 backing pages");
  for (uint32_t i = 0; i < MEM_PAGE; i++) host_buf[i] = (uint8_t)((i * 131u + 17u) & 0xffu);

  // Reserve 3 distinct 64 KiB alias VAs and remap all 3 to host_buf.
  mach_vm_address_t vas[3] = {0, 0, 0};
  for (int i = 0; i < 3; i++) {
    kern_return_t kr = mach_vm_map(mach_task_self(), &vas[i], MEM_PAGE, 0, VM_FLAGS_ANYWHERE,
                                   MEMORY_OBJECT_NULL, 0, FALSE, VM_PROT_NONE, VM_PROT_READ | VM_PROT_WRITE, VM_INHERIT_NONE);
    CHECK(kr == KERN_SUCCESS, "reserve alias %d", i);
    vm_prot_t cur = VM_PROT_READ | VM_PROT_WRITE, max = VM_PROT_READ | VM_PROT_WRITE;
    kr = mach_vm_remap_new(mach_task_self(), &vas[i], MEM_PAGE, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE,
                           mach_task_self(), (mach_vm_address_t)host_buf, FALSE, &cur, &max, VM_INHERIT_NONE);
    CHECK(kr == KERN_SUCCESS, "initial remap alias %d", i);
  }
  // Alias 0: all RW. Alias 1: all RO (Coherence Both). Alias 2: mixed [R, RW, R, none].
  CHECK(mprotect((void *)vas[1], MEM_PAGE, PROT_READ) == 0, "mprotect va1 RO");
  CHECK(mprotect((void *)(vas[2] + 0 * 16384), 16384, PROT_READ) == 0, "va2 p0 R");
  CHECK(mprotect((void *)(vas[2] + 2 * 16384), 16384, PROT_READ) == 0, "va2 p2 R");
  CHECK(mprotect((void *)(vas[2] + 3 * 16384), 16384, PROT_NONE) == 0, "va2 p3 NONE");

  uint64_t alias_vas[3] = {(uint64_t)vas[0], (uint64_t)vas[1], (uint64_t)vas[2]};
  uint8_t rights[12] = {
      MEM_R | MEM_W, MEM_R | MEM_W, MEM_R | MEM_W, MEM_R | MEM_W,
      MEM_R,         MEM_R,         MEM_R,         MEM_R,
      MEM_R,         MEM_R | MEM_W, MEM_R,         0,
  };

  // Promote: host_buf -> slab_buf.
  CHECK(memMigrateAliasesHost(slab_buf, host_buf, alias_vas, rights, 3u) == 1, "migrate host -> slab");
  // Overwrite host_buf to show that the addresses now lead to slab_buf.
  memset(host_buf, 0xAA, MEM_PAGE);

  int match = 1;
  const uint8_t *p0 = (const uint8_t *)(uintptr_t)vas[0];
  const uint8_t *p1 = (const uint8_t *)(uintptr_t)vas[1];
  const uint8_t *p2 = (const uint8_t *)(uintptr_t)vas[2];
  for (uint32_t i = 0; i < MEM_PAGE; i++) {
    uint8_t exp = (uint8_t)((i * 131u + 17u) & 0xffu);
    if (slab_buf[i] != exp || p0[i] != exp || p1[i] != exp) { match = 0; break; }
    if (i < 3u * 16384u && p2[i] != exp) { match = 0; break; }
  }
  CHECK(match, "all 64 KiB bytes exact across slab_buf and all 3 aliases after promote");

  // Verify live alias coherence + exact VM protections.
  ((uint8_t *)(uintptr_t)vas[0])[16384 + 7] = 0x5Au;
  CHECK(slab_buf[16384 + 7] == 0x5Au && p1[16384 + 7] == 0x5Au && p2[16384 + 7] == 0x5Au,
        "live write through va0 visible in slab_buf, va1, va2");
  CHECK(query_prot(vas[0]) == (VM_PROT_READ | VM_PROT_WRITE), "va0 is RW");
  CHECK(query_prot(vas[1]) == VM_PROT_READ, "va1 stayed strictly RO");
  CHECK(query_prot(vas[2] + 0 * 16384) == VM_PROT_READ, "va2 p0 stayed RO");
  CHECK(query_prot(vas[2] + 1 * 16384) == (VM_PROT_READ | VM_PROT_WRITE), "va2 p1 stayed RW");
  CHECK(query_prot(vas[2] + 2 * 16384) == VM_PROT_READ, "va2 p2 stayed RO");
  CHECK(query_prot(vas[2] + 3 * 16384) == VM_PROT_NONE, "va2 p3 stayed NONE");

  // Demote back: slab_buf -> host_buf2.
  CHECK(memMigrateAliasesHost(host_buf2, slab_buf, alias_vas, rights, 3u) == 1, "migrate slab -> host2");
  memset(slab_buf, 0x55, MEM_PAGE);
  CHECK(host_buf2[16384 + 7] == 0x5Au && p1[16384 + 7] == 0x5Au && p2[16384 + 7] == 0x5Au,
        "demote back preserves updated byte and detaches slab_buf");
  CHECK(query_prot(vas[1]) == VM_PROT_READ && query_prot(vas[2] + 3 * 16384) == VM_PROT_NONE,
        "demote back preserves PROT_READ and PROT_NONE");

  for (int i = 0; i < 3; i++) mach_vm_deallocate(mach_task_self(), vas[i], MEM_PAGE);
  munmap(host_buf, MEM_PAGE);
  munmap(slab_buf, MEM_PAGE);
  munmap(host_buf2, MEM_PAGE);
}

// 5: large commits split into 4 MiB slabs, linear runs up to 16 MiB contiguous, slabs given back when read-only pages move, and unmapped pages with
// high numbers
static void test_bulk_split_reclaim_and_unmap(void) {
  // 1. Pure chunk-length policy verification.
  CHECK(memSlabChunkLen(64u, 256u, 1u, 1) == 1u, "small 1p contig -> 1p");
  CHECK(memSlabChunkLen(64u, 256u, 64u, 1) == 64u, "4 MiB contig -> 64p");
  CHECK(memSlabChunkLen(64u, 256u, 128u, 1) == 128u, "8 MiB SharedLinear contig -> 128p");
  CHECK(memSlabChunkLen(64u, 256u, 256u, 1) == 256u, "16 MiB SharedLinear contig -> 256p");
  CHECK(memSlabChunkLen(64u, 256u, 257u, 1) == 64u, ">16 MiB bulk contig -> split to 64p (4 MiB)");
  CHECK(memSlabChunkLen(64u, 256u, 1024u, 1) == 64u, "64 MiB bulk contig -> split to 64p (4 MiB)");
  CHECK(memSlabChunkLen(64u, 256u, 192u, 0) == 64u, "scattered 12 MiB -> split to 64p (4 MiB)");

  // 2. End-to-end CPU-only Mem decouple harness (zero Metal device).
  Mem *m = memDecoupleTestCreate(64u, 256u);
  CHECK(m != NULL && memDecoupleEnabled(m) == 1, "decouple test Mem created");

  // A large impl_Commit / VirtualAlloc(MEM_GRAPHICS) (1152 pages = 72 MiB) must stay on 64 MiB (1024p) slabs, which is EXT_DEFAULT, so that linear
  // readback textures never cross an extent (MEM_LIN_REJ_CROSS_EXTENT); the remaining 128p go into an 8 MiB slab.
  CHECK(memDecoupleTestCommitFresh(m, 0u, 1152u) == 1, "bulk 72 MiB commit");
  int first_64mb = 1, rem_8mb = 1;
  for (uint32_t p = 0u; p < 1024u; p++) {
    if (memDecoupleTestPageSlabCap(m, p) != 1024u) { first_64mb = 0; break; }
  }
  for (uint32_t p = 1024u; p < 1152u; p++) {
    if (memDecoupleTestPageSlabCap(m, p) != 128u) { rem_8mb = 0; break; }
  }
  CHECK(first_64mb && rem_8mb, "72 MiB impl_Commit -> 64 MiB (1024p) + 8 MiB (128p) slabs");
  MemPageCensus pc = {0};
  memPageCensus(m, &pc);
  CHECK(pc.gpu_slabs_live == 2u && pc.gpu_slab_bytes == 1152ull * MEM_PAGE,
        "72 MiB impl_Commit -> 2 live slabs (got %llu, %llu bytes)",
        (unsigned long long)pc.gpu_slabs_live, (unsigned long long)pc.gpu_slab_bytes);

  // A contiguous XMemMapPhysicalPages map of more than 16 MiB (512 pages = 32 MiB, promotePagesLocked) must be split into 8 slabs of 4 MiB (64p), so
  // that the read-only pages of the streaming pool give slabs back.
  uint32_t bulk512[512];
  for (uint32_t i = 0u; i < 512u; i++) bulk512[i] = 1200u + i;
  CHECK(memDecoupleTestPromotePages(m, bulk512, 512u) == 1, "bulk 32 MiB XMemMap promote");
  int bulk_4mb = 1;
  for (uint32_t i = 0u; i < 512u; i++) {
    if (memDecoupleTestPageSlabCap(m, bulk512[i]) != 64u) { bulk_4mb = 0; break; }
  }
  CHECK(bulk_4mb, "all 512 pages of 32 MiB streaming pool map live in 4 MiB (64p) slabs");

  // Single <= 16 MiB contiguous run (192 pages = 12 MiB) stays in ONE 16 MiB (256p) slab for SharedLinear.
  uint32_t contig192[192];
  for (uint32_t i = 0u; i < 192u; i++) contig192[i] = 2000u + i;
  CHECK(memDecoupleTestPromotePages(m, contig192, 192u) == 1, "single 12 MiB contig promote");
  CHECK(memDecoupleTestPageSlabCap(m, 2000u) == 256u && memDecoupleTestPageSlabCap(m, 2191u) == 256u,
        "12 MiB contiguous run gets 16 MiB (256p) slab");

  // Scattered 12 MiB texture streaming map (192 non-consecutive pages) splits into 3 x 4 MiB slabs.
  uint32_t scat[192];
  for (uint32_t i = 0u; i < 192u; i++) scat[i] = 4000u + i * 2u;
  CHECK(memDecoupleTestPromotePages(m, scat, 192u) == 1, "scattered 12 MiB promote");
  int scat_4mb = 1;
  for (uint32_t i = 0u; i < 192u; i++) {
    if (memDecoupleTestPageSlabCap(m, scat[i]) != 64u) { scat_4mb = 0; break; }
  }
  CHECK(scat_4mb, "all 192 scattered texture pages live in 4 MiB (64p) slabs");

  // Demote 64 contiguous RO pages (1200..1263, filling one 4 MiB slab) -> must reclaim 1 full 4 MiB slab.
  uint32_t ro64[64];
  for (uint32_t i = 0u; i < 64u; i++) ro64[i] = 1200u + i;
  memDecoupleTestMarkRoUnmapped(m, ro64, 64u, 10u);
  uint32_t mig_ro = memDemoteIdlePages(m, 256u);
  CHECK(mig_ro == 64u, "RO demote migrated all 64 pages (got %u)", mig_ro);
  memPageCensus(m, &pc);
  CHECK(pc.demoted_ro == 64u && pc.slabs_reclaimed == 1u,
        "RO demotion reclaimed 1 full 4 MiB slab (demoted_ro=%llu reclaimed=%llu)",
        (unsigned long long)pc.demoted_ro, (unsigned long long)pc.slabs_reclaimed);

  // Unmapped pages with high numbers (50000..50063, beyond max_pages*16 = 4096): one memDemoteIdlePages call must find all 64, count them in
  // demoted_unmap and give the slab back.
  CHECK(memDecoupleTestCommitFresh(m, 50000u, 64u) == 1, "high-index 4 MiB commit");
  uint32_t unmap64[64];
  for (uint32_t i = 0u; i < 64u; i++) unmap64[i] = 50000u + i;
  memDecoupleTestMarkUnmapped(m, unmap64, 64u, 20u);
  uint32_t mig_unmap = memDemoteIdlePages(m, 256u);
  CHECK(mig_unmap == 64u, "unmap demote migrated all 64 high-index pages (got %u)", mig_unmap);
  memPageCensus(m, &pc);
  CHECK(pc.demoted_unmap == 64u && pc.slabs_reclaimed == 2u,
        "unmap reclamation incremented demoted_unmap=64 and reclaimed slab (unmap=%llu reclaimed=%llu)",
        (unsigned long long)pc.demoted_unmap, (unsigned long long)pc.slabs_reclaimed);

  memDecoupleTestDestroy(m);
}

// 6: read-only pages with 2 references as CopyPageMappingsBatchX makes them (dst_va GPU only, pool_va CPU and GPU), the counters, no barrier on a
// queue with hw!=0, and a partial unmap followed by a write
static void test_cpm_ro_demote_subcounters_and_hw_gate(void) {
  Mem *m = memDecoupleTestCreate(64u, 256u);
  CHECK(m != NULL, "test Mem created");

  // Promote 64 streaming pages [100..163] into ONE 4 MiB slab (all start with refs=1 from harness; reset via SetupMap).
  uint32_t pgs[64];
  for (uint32_t i = 0u; i < 64u; i++) pgs[i] = 100u + i;
  CHECK(memDecoupleTestPromotePages(m, pgs, 64u) == 1, "promote 64 streaming pages");
  // The state as CopyPageMappingsBatchX leaves it: pool_va (0x8f48800000 + i*64K): CPU + GPU mapped to p (refs=1) dst_va  (0x8c4ba00000 + i*64K):
  // GPU-only mapped to p (cpu[dst_g] == 0, gpu[dst_g] == p+1, refs=2) lacks_mask = 0xF (all 4 16 KiB parts PROT_READ / Coherence Both)
  const uint64_t pool_base = 0x8f48800000ull;
  const uint64_t dst_base  = 0x8c4ba00000ull;
  uint64_t dst_vas[64];
  for (uint32_t i = 0u; i < 64u; i++) {
    uint32_t p = pgs[i];
    // Reset harness ref by marking unmapped first, then mapping pool_va (CPU+GPU) + dst_va (GPU-only).
    memDecoupleTestMarkUnmapped(m, &p, 1u, 0u);
    dst_vas[i] = dst_base + (uint64_t)i * MEM_PAGE;
    memDecoupleTestSetupMap(m, pool_base + (uint64_t)i * MEM_PAGE, p, 1, 1, 0xFu);
    memDecoupleTestSetupMap(m, dst_vas[i], p, 0, 1, 0xFu);
  }

  // Test rejection sub-counters first (distinct pages outside [100..163]).
  uint64_t bad_va = 0x8c50000000ull;
  uint32_t bad_p_unalloc = 500u;
  CHECK(memDemoteRoPages(m, &bad_va, &bad_p_unalloc, 1u) == 0u, "unalloc page rejected");
  uint32_t p_gmis = 501u;
  CHECK(memDecoupleTestPromotePages(m, &p_gmis, 1u) == 1, "promote p_gmis");
  CHECK(memDemoteRoPages(m, &bad_va, &p_gmis, 1u) == 0u, "gpu mismatch rejected");
  // CPU mismatch: cpu[g] points to 502 while gpu[g] points to 501.
  uint32_t p_cmis = 502u;
  CHECK(memDecoupleTestPromotePages(m, &p_cmis, 1u) == 1, "promote p_cmis");
  uint64_t cmis_va = 0x8c50010000ull;
  memDecoupleTestSetupMap(m, cmis_va, p_cmis, 1, 0, 0xFu);
  memDecoupleTestSetupMap(m, cmis_va, p_gmis, -1, 1, 0xFu);
  CHECK(memDemoteRoPages(m, &cmis_va, &p_gmis, 1u) == 0u, "cpu mismatch rejected");

  MemPageCensus pc = {0};
  memPageCensus(m, &pc);
  CHECK(pc.ro_rej_no_page == 1u && pc.ro_rej_gpu_mismatch == 1u &&
        pc.ro_rej_cpu_mismatch == 1u && pc.ro_rej_map == 3u,
        "sub-counters exact (nopg=%llu gpu=%llu cpu=%llu map=%llu)",
        (unsigned long long)pc.ro_rej_no_page, (unsigned long long)pc.ro_rej_gpu_mismatch,
        (unsigned long long)pc.ro_rej_cpu_mismatch, (unsigned long long)pc.ro_rej_map);

  // Submit all 64 of these pages; every one must be accepted.
  uint32_t acc = memDemoteRoPages(m, dst_vas, pgs, 64u);
  CHECK(acc == 64u, "all 64 CopyPageMappingsBatchX 2-ref RO pages accepted (got %u)", acc);
  CHECK(memHasPendingDecoupleOps(m) == 1 && memHasPendingPromote(m) == 0,
        "pending decouple ops=1, promote=0 after memDemoteRoPages");
  // Re-submitting same 64 pages increments ro_rej_already_demoted == 64.
  CHECK(memDemoteRoPages(m, dst_vas, pgs, 64u) == 0u, "duplicate submit rejected as already_demoted");
  memPageCensus(m, &pc);
  CHECK(pc.ro_rej_already_demoted == 64u && pc.ro_rej_refs == 0u && pc.ro_rej_lacks == 0u,
        "already_demoted=64 refs=0 lacks=0 (got %llu/%llu/%llu)",
        (unsigned long long)pc.ro_rej_already_demoted, (unsigned long long)pc.ro_rej_refs,
        (unsigned long long)pc.ro_rej_lacks);

  // A submit on a queue with hw!=0 (skip_decouple_ops=1) must not make barrier=1 or drain demote_q.
  int bar_hw2 = -1;
  CHECK(memDecoupleTestSubmit(m, 1u, 1, &bar_hw2) == MEM_OK && bar_hw2 == 0,
        "hw!=0 submit with pending demote_q MUST keep barrier=0 (got %d)", bar_hw2);
  CHECK(memHasPendingDecoupleOps(m) == 1 && memDecoupleTestDemoteState(m, pgs[0]) == 1u /* DEMOTE_PENDING_UNMAP */,
        "demote_q preserved across hw!=0 ticket");

  // Primary hw=0 submit (skip_decouple_ops=0) must drain demote_q, set barrier=1, and move all 64 pages to DEMOTE_UNMAPPED.
  int bar_hw0 = 0;
  CHECK(memDecoupleTestSubmit(m, 2u, 0, &bar_hw0) == MEM_OK && bar_hw0 == 1,
        "hw=0 submit drained demote_q with barrier=1 (got %d)", bar_hw0);
  CHECK(memHasPendingDecoupleOps(m) == 0, "demote_q empty after hw=0 submit");
  int all_unmapped = 1;
  for (uint32_t i = 0u; i < 64u; i++) {
    if (memDecoupleTestDemoteState(m, pgs[i]) != 2u /* DEMOTE_UNMAPPED */) { all_unmapped = 0; break; }
  }
  CHECK(all_unmapped, "all 64 CPM pages transitioned to DEMOTE_UNMAPPED");

  // memDemoteIdlePages migrates all 64 CPM pages to host_arena and reclaims the full 4 MiB slab.
  uint32_t mig = memDemoteIdlePages(m, 256u);
  CHECK(mig == 64u, "migrated all 64 CPM pages to host_arena (got %u)", mig);
  // Re-submitting an already-host-only page (gpu_slot == MEM_NONE) increments ro_rej_already_host.
  CHECK(memDemoteRoPages(m, &dst_vas[1], &pgs[1], 1u) == 0u, "already-host page rejected");
  memPageCensus(m, &pc);
  CHECK(pc.demoted_ro == 64u && pc.slabs_reclaimed == 1u &&
        pc.ro_rej_already_host == 1u && memDecoupleTestDemoteState(m, pgs[0]) == 3u /* DEMOTE_HOST */,
        "CPM RO demotion reclaimed full 4 MiB slab (demoted_ro=%llu reclaimed=%llu host_rej=%llu st=%u)",
        (unsigned long long)pc.demoted_ro, (unsigned long long)pc.slabs_reclaimed,
        (unsigned long long)pc.ro_rej_already_host,
        (unsigned)memDecoupleTestDemoteState(m, pgs[0]));

  // Only dst_va[0] is unmapped on the GPU (the texture goes, pool_va[0] stays): must move from demoted_gpu2 to demoted_gpu and keep page 0 in
  // DEMOTE_HOST.
  memDecoupleTestGpuUnmapVa(m, dst_vas[0], 3u);
  CHECK(memDecoupleTestDemoteState(m, pgs[0]) == 3u /* DEMOTE_HOST */ &&
        memDecoupleTestPageSlabCap(m, pgs[0]) == 0u,
        "partial dst_va unmap keeps page in DEMOTE_HOST (st=%u cap=%u)",
        (unsigned)memDecoupleTestDemoteState(m, pgs[0]), memDecoupleTestPageSlabCap(m, pgs[0]));

  // Subsequent CPU write to pool_va[0] must re-promote page 0 to a GPU slab and queue pool_va[0] in promote_q.
  CHECK(memDecoupleTestTriggerWritePromote(m, pgs[0]) == 1, "CPU write re-promoted page 0");
  CHECK(memDecoupleTestDemoteState(m, pgs[0]) == 0u /* DEMOTE_NONE */ &&
        memDecoupleTestPageSlabCap(m, pgs[0]) == 64u &&
        memHasPendingPromote(m) == 1,
        "page 0 back in 4 MiB slab with promote_q pending (st=%u cap=%u prom=%d)",
        (unsigned)memDecoupleTestDemoteState(m, pgs[0]), memDecoupleTestPageSlabCap(m, pgs[0]),
        memHasPendingPromote(m));

  // hw!=0 submit must not drain promote_q; hw=0 submit drains promote_q with barrier=1.
  bar_hw2 = -1;
  CHECK(memDecoupleTestSubmit(m, 4u, 1, &bar_hw2) == MEM_OK && bar_hw2 == 0 && memHasPendingPromote(m) == 1,
        "hw!=0 keeps promote_q pending with barrier=0");
  bar_hw0 = 0;
  CHECK(memDecoupleTestSubmit(m, 5u, 0, &bar_hw0) == MEM_OK && bar_hw0 == 1 && memHasPendingPromote(m) == 0,
        "hw=0 drains promote_q with barrier=1");

  memDecoupleTestDestroy(m);
}

// Test 7: 1 MiB (16-page) default streaming slabs, neighbor-live reclamation, & 64 MiB impl_Commit
static void test_1mib_default_slabs_and_reclamation(void) {
  // 1. Chunk-length policy for 1 MiB (16p) default + 16 MiB (256p) contig_max.
  CHECK(memSlabChunkLen(0u, 256u, 1024u, 1) == 16u, "default_pages=0 falls back to 16p (1 MiB)");
  CHECK(memSlabChunkLen(16u, 256u, 1u, 1) == 1u, "1p contig -> 1p");
  CHECK(memSlabChunkLen(16u, 256u, 16u, 1) == 16u, "1 MiB contig -> 16p");
  CHECK(memSlabChunkLen(16u, 256u, 32u, 1) == 32u, "2 MiB contig -> 32p");
  CHECK(memSlabChunkLen(16u, 256u, 64u, 1) == 64u, "4 MiB contig -> 64p");
  CHECK(memSlabChunkLen(16u, 256u, 256u, 1) == 256u, "16 MiB SharedLinear contig -> 256p");
  CHECK(memSlabChunkLen(16u, 256u, 257u, 1) == 16u, ">16 MiB bulk contig -> split to 16p (1 MiB)");
  CHECK(memSlabChunkLen(16u, 256u, 192u, 0) == 16u, "scattered 12 MiB -> split to 16p (1 MiB)");

  // 2. memDecoupleTestCreate(0, 256) defaults to 1 MiB (16p) slabs.
  Mem *m = memDecoupleTestCreate(0u, 256u);
  CHECK(m != NULL && memDecoupleEnabled(m) == 1, "1 MiB default decouple test Mem created");
  MemPageCensus pc = {0};
  memPageCensus(m, &pc);
  CHECK(pc.slab_default_mib == 1u && pc.slab_contig_max_mib == 16u,
        "census reports def=1MiB cmax=16MiB (got %u/%u)", pc.slab_default_mib, pc.slab_contig_max_mib);

  // 3. impl_Commit / VirtualAlloc(MEM_GRAPHICS) (72 MiB = 1152p) must remain on 64 MiB + 8 MiB slabs (0 cross-extent).
  CHECK(memDecoupleTestCommitFresh(m, 0u, 1152u) == 1, "72 MiB impl_Commit under 1 MiB default");
  int c_64 = 1, c_8 = 1;
  for (uint32_t p = 0u; p < 1024u; p++) if (memDecoupleTestPageSlabCap(m, p) != 1024u) { c_64 = 0; break; }
  for (uint32_t p = 1024u; p < 1152u; p++) if (memDecoupleTestPageSlabCap(m, p) != 128u) { c_8 = 0; break; }
  CHECK(c_64 && c_8, "impl_Commit keeps 64 MiB (1024p) + 8 MiB (128p) slabs");

  // 4. Promote 32 scattered/streaming pages -> 2 x 1 MiB (16p) slabs.
  uint32_t stream32[32];
  for (uint32_t i = 0u; i < 32u; i++) stream32[i] = 2000u + i * 2u;
  CHECK(memDecoupleTestPromotePages(m, stream32, 32u) == 1, "promote 32 streaming pages into 1 MiB slabs");
  int all_1mb = 1;
  for (uint32_t i = 0u; i < 32u; i++) if (memDecoupleTestPageSlabCap(m, stream32[i]) != 16u) { all_1mb = 0; break; }
  CHECK(all_1mb, "all 32 streaming pages live in 1 MiB (16p) slabs");
  memPageCensus(m, &pc);
  CHECK(pc.gpu_slabs_live == 4u, "2 impl_Commit + 2 x 1 MiB streaming slabs = 4 live (got %llu)",
        (unsigned long long)pc.gpu_slabs_live);

  // 5. Only the first 16 read-only pages (slab A) move while the next 16 (slab B) stay: must give back the 1 MiB slab A and keep slab B.
  memDecoupleTestMarkRoUnmapped(m, stream32, 16u, 10u);
  uint32_t mig = memDemoteIdlePages(m, 64u);
  CHECK(mig == 16u, "migrated 16 RO pages from 1 MiB slab (got %u)", mig);
  memPageCensus(m, &pc);
  CHECK(pc.slabs_reclaimed == 1u && pc.gpu_slabs_live == 3u && pc.demoted_ro == 16u,
        "1 MiB slab reclaimed while neighbor 1 MiB slab stays live (reclaimed=%llu live=%llu ro=%llu)",
        (unsigned long long)pc.slabs_reclaimed, (unsigned long long)pc.gpu_slabs_live,
        (unsigned long long)pc.demoted_ro);
  CHECK(memDecoupleTestPageSlabCap(m, stream32[0]) == 0u &&
        memDecoupleTestPageSlabCap(m, stream32[16]) == 16u,
        "demoted slab A page is host-only while neighbor slab B page remains in 1 MiB slab");

  // 6. Single contiguous 2 MiB (32p) and 12 MiB (192p) XMemMapPhysicalPages runs stay in 2 MiB / 16 MiB slabs.
  uint32_t c32[32], c192[192];
  for (uint32_t i = 0u; i < 32u; i++) c32[i] = 3000u + i;
  for (uint32_t i = 0u; i < 192u; i++) c192[i] = 4000u + i;
  CHECK(memDecoupleTestPromotePages(m, c32, 32u) == 1, "2 MiB contiguous promote");
  CHECK(memDecoupleTestPromotePages(m, c192, 192u) == 1, "12 MiB contiguous promote");
  CHECK(memDecoupleTestPageSlabCap(m, 3000u) == 32u && memDecoupleTestPageSlabCap(m, 3031u) == 32u,
        "2 MiB contiguous run sits in ONE 2 MiB (32p) slab");
  CHECK(memDecoupleTestPageSlabCap(m, 4000u) == 256u && memDecoupleTestPageSlabCap(m, 4191u) == 256u,
        "12 MiB contiguous run sits in ONE 16 MiB (256p) slab");

  // 7. Bulk > 16 MiB contiguous streaming map (512p = 32 MiB) splits into 32 x 1 MiB (16p) slabs.
  uint32_t bulk512[512];
  for (uint32_t i = 0u; i < 512u; i++) bulk512[i] = 5000u + i;
  CHECK(memDecoupleTestPromotePages(m, bulk512, 512u) == 1, "32 MiB bulk streaming map");
  int bulk_1mb = 1;
  for (uint32_t i = 0u; i < 512u; i++) if (memDecoupleTestPageSlabCap(m, bulk512[i]) != 16u) { bulk_1mb = 0; break; }
  CHECK(bulk_1mb, "32 MiB bulk streaming map splits into 1 MiB (16p) slabs");

  memDecoupleTestDestroy(m);
}

// 8: read-only pages with 3 and 4 references, a partial unmap that keeps DEMOTE_HOST, a CPU write that brings all remaining ones back, a partial
// unmap in the same ticket, and 5 references, which are refused
static void test_multi_va_3ref_4ref_ro_demote_and_5ref_reject(void) {
  Mem *m = memDecoupleTestCreate(16u, 256u);
  CHECK(m != NULL, "multi-VA 1 MiB test Mem created");
  uint64_t next_ticket = 1u;

  // Part A: 3-ref CopyPageMappingsBatchX topology (pool_va CPU+GPU + dst_va1 GPU-only + dst_va2 GPU-only)
  uint32_t p3[16];
  for (uint32_t i = 0u; i < 16u; i++) p3[i] = 100u + i;
  CHECK(memDecoupleTestPromotePages(m, p3, 16u) == 1, "promote 16 pages for 3-ref 1 MiB slab");
  const uint64_t pool3 = 0x8f10000000ull;
  const uint64_t dst3a = 0x8c10000000ull;
  const uint64_t dst3b = 0x8c11000000ull;
  uint64_t dst3a_vas[16];
  for (uint32_t i = 0u; i < 16u; i++) {
    uint32_t p = p3[i];
    memDecoupleTestMarkUnmapped(m, &p, 1u, 0u);
    dst3a_vas[i] = dst3a + (uint64_t)i * MEM_PAGE;
    memDecoupleTestSetupMap(m, pool3 + (uint64_t)i * MEM_PAGE, p, 1, 1, 0xFu);
    memDecoupleTestSetupMap(m, dst3a_vas[i], p, 0, 1, 0xFu);
    memDecoupleTestSetupMap(m, dst3b + (uint64_t)i * MEM_PAGE, p, 0, 1, 0xFu);
  }
  CHECK(memDemoteRoPages(m, dst3a_vas, p3, 16u) == 16u, "all 16 3-ref CPM pages accepted");
  CHECK(memDecoupleTestTrackedCount(m, p3[0]) == 3u, "page 0 tracks all 3 GPU granules");
  int bar = 0;
  CHECK(memDecoupleTestSubmit(m, next_ticket++, 0, &bar) == MEM_OK && bar == 1, "3-ref demote_q submit barrier=1");
  CHECK(memDemoteIdlePages(m, 64u) == 16u, "migrated all 16 3-ref pages to host_arena");
  MemPageCensus pc = {0};
  memPageCensus(m, &pc);
  CHECK(pc.slabs_reclaimed == 1u && pc.demoted_ro == 16u && pc.ro_rej_refs == 0u,
        "3-ref demotion reclaimed full 1 MiB slab (reclaimed=%llu ro=%llu rej_refs=%llu)",
        (unsigned long long)pc.slabs_reclaimed, (unsigned long long)pc.demoted_ro,
        (unsigned long long)pc.ro_rej_refs);

  // Partial unmap of 1 of 3 refs (dst3a[0]) must compact tracked count 3 -> 2 and keep DEMOTE_HOST.
  memDecoupleTestGpuUnmapVa(m, dst3a_vas[0], next_ticket++);
  CHECK(memDecoupleTestDemoteState(m, p3[0]) == 3u /* DEMOTE_HOST */ &&
        memDecoupleTestTrackedCount(m, p3[0]) == 2u &&
        memDecoupleTestPageSlabCap(m, p3[0]) == 0u,
        "partial unmap of 1/3 refs keeps DEMOTE_HOST with 2 tracked granules (st=%u cnt=%u cap=%u)",
        (unsigned)memDecoupleTestDemoteState(m, p3[0]),
        memDecoupleTestTrackedCount(m, p3[0]), memDecoupleTestPageSlabCap(m, p3[0]));

  // CPU write re-promotion of p3[0] must re-promote to a 1 MiB slab and queue exactly the 2 remaining refs.
  CHECK(memDecoupleTestTriggerWritePromote(m, p3[0]) == 1, "CPU write re-promoted 2-remaining-ref page");
  CHECK(memDecoupleTestDemoteState(m, p3[0]) == 0u /* DEMOTE_NONE */ &&
        memDecoupleTestTrackedCount(m, p3[0]) == 0u &&
        memDecoupleTestPageSlabCap(m, p3[0]) == 16u &&
        memDecoupleTestPendingPromoteCount(m) == 2u,
        "re-promote queued exact 2 remaining refs (st=%u cap=%u prom_cnt=%u)",
        (unsigned)memDecoupleTestDemoteState(m, p3[0]), memDecoupleTestPageSlabCap(m, p3[0]),
        memDecoupleTestPendingPromoteCount(m));
  CHECK(memDecoupleTestSubmit(m, next_ticket++, 0, &bar) == MEM_OK && bar == 1 &&
        memDecoupleTestPendingPromoteCount(m) == 0u,
        "hw0 submit drained 2 remaining promote_q refs");

  // Part B: 4-ref CopyPageMappingsBatchX topology (pool_va + 3 GPU-only dst_vas)
  uint32_t p4[16];
  for (uint32_t i = 0u; i < 16u; i++) p4[i] = 200u + i;
  CHECK(memDecoupleTestPromotePages(m, p4, 16u) == 1, "promote 16 pages for 4-ref 1 MiB slab");
  const uint64_t pool4 = 0x8f20000000ull;
  const uint64_t dst4a = 0x8c20000000ull;
  const uint64_t dst4b = 0x8c21000000ull;
  const uint64_t dst4c = 0x8c22000000ull;
  uint64_t dst4a_vas[16];
  for (uint32_t i = 0u; i < 16u; i++) {
    uint32_t p = p4[i];
    memDecoupleTestMarkUnmapped(m, &p, 1u, 0u);
    dst4a_vas[i] = dst4a + (uint64_t)i * MEM_PAGE;
    memDecoupleTestSetupMap(m, pool4 + (uint64_t)i * MEM_PAGE, p, 1, 1, 0xFu);
    memDecoupleTestSetupMap(m, dst4a_vas[i], p, 0, 1, 0xFu);
    memDecoupleTestSetupMap(m, dst4b + (uint64_t)i * MEM_PAGE, p, 0, 1, 0xFu);
    memDecoupleTestSetupMap(m, dst4c + (uint64_t)i * MEM_PAGE, p, 0, 1, 0xFu);
  }
  CHECK(memDemoteRoPages(m, dst4a_vas, p4, 16u) == 16u, "all 16 4-ref CPM pages accepted");
  CHECK(memDecoupleTestTrackedCount(m, p4[0]) == 4u, "4-ref page tracks all 4 GPU granules");
  CHECK(memDecoupleTestSubmit(m, next_ticket++, 0, &bar) == MEM_OK && bar == 1, "4-ref demote_q submit barrier=1");
  CHECK(memDemoteIdlePages(m, 64u) == 16u, "migrated all 16 4-ref pages to host_arena");
  memPageCensus(m, &pc);
  CHECK(pc.slabs_reclaimed == 2u && pc.demoted_ro == 32u && pc.ro_rej_refs == 0u,
        "4-ref demotion reclaimed full 1 MiB slab (reclaimed=%llu ro=%llu)",
        (unsigned long long)pc.slabs_reclaimed, (unsigned long long)pc.demoted_ro);

  // Partial unmap 2 of 4 refs on p4[0] (dst4a + dst4c): stays DEMOTE_HOST with 2 tracked granules.
  memDecoupleTestGpuUnmapVa(m, dst4a + 0ull, next_ticket++);
  CHECK(memDecoupleTestDemoteState(m, p4[0]) == 3u && memDecoupleTestTrackedCount(m, p4[0]) == 3u,
        "4->3 partial unmap keeps DEMOTE_HOST");
  memDecoupleTestGpuUnmapVa(m, dst4c + 0ull, next_ticket++);
  CHECK(memDecoupleTestDemoteState(m, p4[0]) == 3u && memDecoupleTestTrackedCount(m, p4[0]) == 2u,
        "3->2 partial unmap keeps DEMOTE_HOST");

  // Full unmap of all 4 refs on p4[1]: clears cleanly to DEMOTE_NONE while staying host-only.
  memDecoupleTestGpuUnmapVa(m, pool4 + MEM_PAGE, next_ticket++);
  memDecoupleTestGpuUnmapVa(m, dst4a + MEM_PAGE, next_ticket++);
  memDecoupleTestGpuUnmapVa(m, dst4b + MEM_PAGE, next_ticket++);
  CHECK(memDecoupleTestDemoteState(m, p4[1]) == 3u && memDecoupleTestTrackedCount(m, p4[1]) == 1u,
        "3 of 4 unmapped still DEMOTE_HOST with 1 tracked");
  memDecoupleTestGpuUnmapVa(m, dst4c + MEM_PAGE, next_ticket++);
  CHECK(memDecoupleTestDemoteState(m, p4[1]) == 0u && memDecoupleTestTrackedCount(m, p4[1]) == 0u &&
        memDecoupleTestPageSlabCap(m, p4[1]) == 0u,
        "4 of 4 unmapped resets cleanly to DEMOTE_NONE (host-only)");

  // CPU write on p4[0] (2 remaining refs) + CPU write on p4[2] (all 4 refs) -> queues 2 + 4 = 6 promote_q entries.
  CHECK(memDecoupleTestTriggerWritePromote(m, p4[0]) == 1, "re-promote p4[0] (2 refs left)");
  CHECK(memDecoupleTestPendingPromoteCount(m) == 2u, "p4[0] queued 2 remaining refs");
  CHECK(memDecoupleTestTriggerWritePromote(m, p4[2]) == 1, "re-promote p4[2] (all 4 refs)");
  CHECK(memDecoupleTestPendingPromoteCount(m) == 6u, "p4[0]+p4[2] queued 2 + 4 = 6 refs");
  CHECK(memDecoupleTestSubmit(m, next_ticket++, 0, &bar) == MEM_OK && bar == 1 &&
        memDecoupleTestPendingPromoteCount(m) == 0u,
        "hw0 submit drained all 6 promote_q entries");

  // Part C: Same-ticket partial unmap while DEMOTE_PENDING_UNMAP
  uint32_t p_same = 300u;
  CHECK(memDecoupleTestPromotePages(m, &p_same, 1u) == 1, "promote p_same");
  memDecoupleTestMarkUnmapped(m, &p_same, 1u, 0u);
  const uint64_t va_s0 = 0x8f30000000ull, va_s1 = 0x8c30000000ull, va_s2 = 0x8c31000000ull;
  memDecoupleTestSetupMap(m, va_s0, p_same, 1, 1, 0xFu);
  memDecoupleTestSetupMap(m, va_s1, p_same, 0, 1, 0xFu);
  memDecoupleTestSetupMap(m, va_s2, p_same, 0, 1, 0xFu);
  CHECK(memDemoteRoPages(m, &va_s1, &p_same, 1u) == 1u, "queue 3-ref p_same for RO demote");
  // Queue a GPU unmap of va_s2 on the exact same ticket before submit.
  CHECK(memGpuMap(m, va_s2, NULL, 1u, next_ticket) == MEM_OK, "queue same-ticket unmap of va_s2");
  CHECK(memDecoupleTestSubmit(m, next_ticket++, 0, &bar) == MEM_OK && bar == 1, "same-ticket submit");
  CHECK(memDecoupleTestDemoteState(m, p_same) == 2u /* DEMOTE_UNMAPPED */ &&
        memDecoupleTestTrackedCount(m, p_same) == 2u,
        "same-ticket partial unmap cleanly leaves 2 tracked refs in DEMOTE_UNMAPPED (st=%u cnt=%u)",
        (unsigned)memDecoupleTestDemoteState(m, p_same), memDecoupleTestTrackedCount(m, p_same));
  CHECK(memDemoteIdlePages(m, 64u) >= 1u && memDecoupleTestDemoteState(m, p_same) == 3u /* DEMOTE_HOST */,
        "p_same migrated cleanly to DEMOTE_HOST");

  // Part D: 5-ref fail-closed rejection into stat_ro_rej_refs
  uint32_t p5 = 400u;
  CHECK(memDecoupleTestPromotePages(m, &p5, 1u) == 1, "promote 5-ref page");
  memDecoupleTestMarkUnmapped(m, &p5, 1u, 0u);
  const uint64_t va5[5] = {
      0x8f40000000ull, 0x8c40000000ull, 0x8c41000000ull, 0x8c42000000ull, 0x8c43000000ull,
  };
  memDecoupleTestSetupMap(m, va5[0], p5, 1, 1, 0xFu);
  for (int k = 1; k < 5; k++) memDecoupleTestSetupMap(m, va5[k], p5, 0, 1, 0xFu);
  CHECK(memDemoteRoPages(m, &va5[1], &p5, 1u) == 0u, "5-ref page fail-closed rejected");
  memPageCensus(m, &pc);
  CHECK(pc.ro_rej_refs == 1u && memDecoupleTestDemoteState(m, p5) == 0u &&
        memDecoupleTestPageSlabCap(m, p5) == 16u,
        "5-ref rejection recorded in ro_rej_refs=1 and page untouched (rej=%llu st=%u cap=%u)",
        (unsigned long long)pc.ro_rej_refs, (unsigned)memDecoupleTestDemoteState(m, p5),
        memDecoupleTestPageSlabCap(m, p5));

  memDecoupleTestDestroy(m);
}

static void test_defensive_null_and_zero_regression(void) {
  CHECK(memDecoupleEnabled(NULL) == 0, "NULL decouple is 0");
  CHECK(memGpuRangeResident(NULL, MEM_LO, MEM_PAGE) == 1, "NULL resident is 1");
  CHECK(memDemoteRoPages(NULL, NULL, NULL, 0) == 0u, "NULL demote RO is 0");
  CHECK(memDemoteIdlePages(NULL, 16u) == 0u, "NULL demote idle is 0");
  CHECK(memPromoteVaToGpu(NULL, MEM_LO, MEM_PAGE) == MEM_ALIGN, "NULL promote returns MEM_ALIGN");
  MemPageCensus pc = {0};
  pc.total_taken = 999u;
  memPageCensus(NULL, &pc);
  CHECK(pc.total_taken == 0u, "NULL census zeroes output");
}

int main(void) {
  test_slab_pool_alloc_and_r3_contiguity();
  test_slab_pool_r1_reclamation_invariants();
  test_mach_vm_alias_migration_roundtrip();
  test_bulk_split_reclaim_and_unmap();
  test_cpm_ro_demote_subcounters_and_hw_gate();
  test_1mib_default_slabs_and_reclamation();
  test_multi_va_3ref_4ref_ro_demote_and_5ref_reject();
  test_defensive_null_and_zero_regression();
  printf("test_mem_decouple: %d passed, %d failed\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}
