// When guest memory can be bound as one dense piece of a buffer (src/mem/mem_linear.h, the functions that mem.m's memAcquireLinearBinding /
// memValidateLinearBinding / memReleaseLinearBindingAfter call), and texLinearElig (src/tex/tex_layout.c). No Metal device: mem's tables are
// MemLinPage rows made here.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "mem_linear.h"
#include "tex.h"

static int g_fail, g_pass;
#define CHECK(c, ...) do { if (c) g_pass++; else { g_fail++; fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

enum { EXT_PAGES = 256, PHYS = 1u << 22 };
#define VA0 (MEM_LO + 0x40000ull * MEM_PAGE)   // a 64 KiB aligned guest address

// n granules mapped to phys[i] on both CPU and GPU (MEM_NONE: unmapped), reserved, nothing pending.
static void rows(MemLinPage *pg, const uint32_t *phys, uint32_t n) {
  for (uint32_t i = 0; i < n; i++) {
    const uint32_t b = phys[i] == MEM_NONE ? 0 : phys[i] + 1;
    pg[i] = (MemLinPage){b, b, 1, 0};
  }
}
static uint32_t classify(uint64_t va, uint64_t len, const uint32_t *phys, uint32_t n, MemLinearBinding *b) {
  MemLinPage pg[16];
  rows(pg, phys, n);
  return memLinClassify(va, len, pg, n, EXT_PAGES, PHYS, b);
}
static void run(uint32_t *phys, uint32_t first, uint32_t n) { for (uint32_t i = 0; i < n; i++) phys[i] = first + i; }

// binding: placement
static void linear_binding_5_pages_same_extent(void) {
  const uint64_t va = VA0 + 0x1a00, len = 256ull * 256 * 4;   // 256x256 R32F, the ring layout
  uint32_t phys[5]; run(phys, 3 * EXT_PAGES + 10, 5);
  CHECK(memLinPageCount(va, len) == 5, "5 pages, got %llu", (unsigned long long)memLinPageCount(va, len));
  MemLinearBinding b;
  const uint32_t r = classify(va, len, phys, 5, &b);
  CHECK(r == MEM_LIN_OK, "5-page same-extent run accepted, got %s", memLinReasonName(r));
  CHECK(b.extent == 3 && b.first_page == 3 * EXT_PAGES + 10 && b.page_count == 5, "placement ext=%u first=%u n=%u", b.extent, b.first_page, b.page_count);
  CHECK(b.offset == 10ull * MEM_PAGE + 0x1a00 && b.length == len, "offset 0x%llx", (unsigned long long)b.offset);
  CHECK(b.offset + b.length <= (uint64_t)EXT_PAGES * MEM_PAGE, "inside the dense buffer");
  // Exactly at the end of the extent: pages 251..255.
  run(phys, 3 * EXT_PAGES + 251, 5);
  CHECK(classify(va, len, phys, 5, &b) == MEM_LIN_OK && b.offset + b.length <= (uint64_t)EXT_PAGES * MEM_PAGE, "last 5 pages of an extent");
}
static void linear_binding_3_pages_r16(void) {
  const uint64_t va = VA0 + 0x1a00, len = 256ull * 256 * 2;   // 256x256 R16F
  uint32_t phys[3]; run(phys, 7, 3);
  MemLinearBinding b;
  const uint32_t r = classify(va, len, phys, 3, &b);
  CHECK(memLinPageCount(va, len) == 3 && r == MEM_LIN_OK && b.page_count == 3 && b.offset == 7ull * MEM_PAGE + 0x1a00,
        "R16F 3 pages: %s off=0x%llx", memLinReasonName(r), (unsigned long long)b.offset);
  // 1x1 RGBA32F at +0xfd00: one page; 64x64 RG32F at +0x9a00: two pages.
  CHECK(memLinPageCount(VA0 + 0xfd00, 256) == 1 && classify(VA0 + 0xfd00, 256, phys, 1, &b) == MEM_LIN_OK && b.offset == 7ull * MEM_PAGE + 0xfd00, "1x1 RGBA32F");
  CHECK(memLinPageCount(VA0 + 0x9a00, 32768) == 2 && classify(VA0 + 0x9a00, 32768, phys, 2, &b) == MEM_LIN_OK, "64x64 RG32F at +0x9a00");
}
static void linear_binding_cross_extent(void) {
  const uint64_t va = VA0 + 0x1a00, len = 262144;
  uint32_t phys[5]; run(phys, EXT_PAGES - 2, 5);   // 254, 255 | 256, 257, 258: consecutive numbers, two heaps
  MemLinearBinding b;
  const uint32_t r = classify(va, len, phys, 5, &b);
  CHECK(r == MEM_LIN_REJ_CROSS_EXTENT && b.lease == 0 && b.page_count == 0, "cross extent rejected, got %s", memLinReasonName(r));
  run(phys, EXT_PAGES - 1, 2);   // 255 | 256
  CHECK(classify(VA0, 2 * MEM_PAGE, phys, 2, &b) == MEM_LIN_REJ_CROSS_EXTENT, "2 pages across the line");
  // More pages than one extent holds can never be one buffer.
  MemLinPage big[EXT_PAGES + 1];
  for (uint32_t i = 0; i <= EXT_PAGES; i++) big[i] = (MemLinPage){i + 1, i + 1, 1, 0};
  CHECK(memLinClassify(VA0, (EXT_PAGES + 1ull) * MEM_PAGE, big, EXT_PAGES + 1, EXT_PAGES, PHYS, &b) == MEM_LIN_REJ_RANGE, "257 pages: RANGE (as mem.m)");
  CHECK(memLinClassify(VA0, (uint64_t)EXT_PAGES * MEM_PAGE, big, EXT_PAGES, EXT_PAGES, PHYS, &b) == MEM_LIN_OK && b.offset == 0, "a whole extent");
}
static void linear_binding_scatter(void) {
  uint32_t phys[5] = {10, 11, 40, 13, 14};
  MemLinearBinding b;
  CHECK(classify(VA0 + 0x1a00, 262144, phys, 5, &b) == MEM_LIN_REJ_DISCONTIG, "scatter rejected");
  uint32_t gap[3] = {10, 11, 13};
  CHECK(classify(VA0, 3 * MEM_PAGE, gap, 3, &b) == MEM_LIN_REJ_DISCONTIG, "gap rejected");
  uint32_t same[2] = {10, 10};   // one page at two guest VAs
  CHECK(classify(VA0, 2 * MEM_PAGE, same, 2, &b) == MEM_LIN_REJ_DISCONTIG, "alias of one page rejected");
}
static void linear_binding_permutation(void) {
  uint32_t phys[5] = {5, 4, 3, 2, 1};
  MemLinearBinding b;
  CHECK(classify(VA0 + 0x1a00, 262144, phys, 5, &b) == MEM_LIN_REJ_DISCONTIG, "reversed rejected");
  uint32_t swap[5] = {1, 2, 4, 3, 5};
  CHECK(classify(VA0 + 0x1a00, 262144, swap, 5, &b) == MEM_LIN_REJ_DISCONTIG, "one swap rejected");
}
static void linear_binding_cpu_gpu_disagree(void) {
  uint32_t phys[5]; run(phys, 20, 5);
  MemLinPage pg[5]; MemLinearBinding b;
  rows(pg, phys, 5); pg[2].cpu = 999 + 1;   // the CPU alias of granule 2 reaches another page
  CHECK(memLinClassify(VA0 + 0x1a00, 262144, pg, 5, EXT_PAGES, PHYS, &b) == MEM_LIN_REJ_CPU_GPU_MISMATCH, "cpu alias elsewhere");
  rows(pg, phys, 5); pg[4].cpu = 0;         // no CPU alias (a GPU-only granule)
  CHECK(memLinClassify(VA0 + 0x1a00, 262144, pg, 5, EXT_PAGES, PHYS, &b) == MEM_LIN_REJ_CPU_GPU_MISMATCH, "no cpu alias");
  rows(pg, phys, 5); pg[0].cpu = PHYS + 5 + 1;   // host-only CPU memory
  CHECK(memLinClassify(VA0 + 0x1a00, 262144, pg, 5, EXT_PAGES, PHYS, &b) == MEM_LIN_REJ_CPU_GPU_MISMATCH, "host-only cpu page");
  rows(pg, phys, 5); pg[3].pending = 1;     // a map edit outstanding
  CHECK(memLinClassify(VA0 + 0x1a00, 262144, pg, 5, EXT_PAGES, PHYS, &b) == MEM_LIN_REJ_PENDING_EDIT, "pending edit");
}
static void linear_binding_unmapped_last_page(void) {
  uint32_t phys[5]; run(phys, 30, 5); phys[4] = MEM_NONE;
  MemLinearBinding b;
  CHECK(classify(VA0 + 0x1a00, 262144, phys, 5, &b) == MEM_LIN_REJ_UNMAPPED, "missing last page");
  MemLinPage pg[5]; run(phys, 30, 5); rows(pg, phys, 5);
  pg[4].reserved = 0;
  CHECK(memLinClassify(VA0 + 0x1a00, 262144, pg, 5, EXT_PAGES, PHYS, &b) == MEM_LIN_REJ_UNMAPPED, "unreserved last granule");
  rows(pg, phys, 5); pg[4].gpu = pg[4].cpu = PHYS + 1;   // a GPU entry naming host-only memory
  CHECK(memLinClassify(VA0 + 0x1a00, 262144, pg, 5, EXT_PAGES, PHYS, &b) == MEM_LIN_REJ_UNMAPPED, "host-only gpu page");
  // Range shape: length 0, a wrap, a page count that disagrees with the range.
  CHECK(memLinClassify(VA0, 0, pg, 0, EXT_PAGES, PHYS, &b) == MEM_LIN_REJ_RANGE, "length 0");
  CHECK(memLinClassify(UINT64_MAX - 10, 100, pg, 1, EXT_PAGES, PHYS, &b) == MEM_LIN_REJ_RANGE, "wrap");
  CHECK(memLinClassify(VA0 + 0x1a00, 262144, pg, 4, EXT_PAGES, PHYS, &b) == MEM_LIN_REJ_RANGE, "short page list");
}
static void linear_binding_remap_aba(void) {
  uint32_t phys[5]; run(phys, 40, 5);
  MemLinPage pg[5]; uint64_t gen[5] = {3, 9, 9, 1, 7};
  rows(pg, phys, 5);
  MemLinearBinding b;
  CHECK(memLinClassify(VA0 + 0x1a00, 262144, pg, 5, EXT_PAGES, PHYS, &b) == MEM_LIN_OK, "bind");
  b.mapping_gen = 10; b.lease = 1;
  CHECK(memLinStillBound(pg, gen, 5, &b), "unchanged mapping validates");
  // ABA: granule 2 unmapped and mapped back to the very same page (two edits, gen 11 then 12): same pages, new generation.
  gen[2] = 12;
  CHECK(!memLinStillBound(pg, gen, 5, &b), "A->B->A remap of the same page is rejected");
  gen[2] = 9;
  rows(pg, phys, 5); pg[1].gpu = pg[1].cpu = 77 + 1;   // remapped elsewhere (generation unchanged: still caught)
  CHECK(!memLinStillBound(pg, gen, 5, &b), "remap to another page rejected");
  rows(pg, phys, 5); pg[0].pending = 1;
  CHECK(!memLinStillBound(pg, gen, 5, &b), "queued edit rejected");
  rows(pg, phys, 5); pg[3].cpu = 0;
  CHECK(!memLinStillBound(pg, gen, 5, &b), "cpu alias dropped rejected");
  rows(pg, phys, 5);
  CHECK(!memLinStillBound(pg, gen, 4, &b), "page count mismatch rejected");
  b.lease = 0;
  CHECK(!memLinStillBound(pg, gen, 5, &b), "released binding never validates");
}

// binding: lifetime (a mock physical allocator over the same lease core mem.m uses)
typedef struct {
  uint8_t taken[64];
  uint32_t pin[64];
  uint8_t zombie[64];
  MemLinLeases L;
  int drops, retires, ext_pins;
} Mock;
static void mock_init(Mock *k) { memset(k, 0, sizeof *k); k->L.pin = k->pin; k->L.zombie = k->zombie; k->L.phys_pages = 64; }
static uint32_t mock_alloc(Mock *k, uint32_t n) { // mem.m numbers(): the first n consecutive free (not taken) numbers
  for (uint32_t i = 0; i + n <= 64; i++) {
    uint32_t j = 0; while (j < n && !k->taken[i + j]) j++;
    if (j == n) { for (j = 0; j < n; j++) k->taken[i + j] = 1; return i; }
  }
  return MEM_NONE;
}
static void mock_drop(void *ctx, uint32_t p) { Mock *k = ctx; k->taken[p] = 0; k->drops++; }
static void mock_retired(void *ctx, const MemLinRel *r) { Mock *k = ctx; (void)r; k->retires++; k->ext_pins--; }
static void mock_free(Mock *k, uint32_t first, uint32_t n) { // mem.m memFree / strip: dropOrDefer
  for (uint32_t i = 0; i < n; i++) if (!memLinFreeOrDefer(&k->L, first + i)) mock_drop(k, first + i);
}
static uint64_t mock_bind(Mock *k, uint32_t first, uint32_t n) { k->ext_pins++; return memLinPin(&k->L, first, n); }
static void linear_binding_page_pin_blocks_recycle(void) {
  Mock k; mock_init(&k);
  CHECK(mock_alloc(&k, 3) == 0, "warm-up");
  const uint32_t p = mock_alloc(&k, 5);
  CHECK(p == 3, "pages 3..7, got %u", p);
  const uint64_t lease = mock_bind(&k, p, 5);
  CHECK(lease != 0 && k.L.live == 1, "bound");
  // The owner frees the pages while the binding is live: none is dropped, all become zombies (still taken).
  mock_free(&k, p, 5);
  CHECK(k.drops == 0 && k.L.deferred_drops == 5 && k.taken[p] && memLinIsZombie(&k.L, p), "free deferred");
  const uint32_t q = mock_alloc(&k, 5);
  CHECK(q == 8, "a new allocation never reuses pinned pages (got %u)", q);
  mock_free(&k, q, 5);   // unpinned pages drop at once
  CHECK(k.drops == 5 && !k.taken[q], "unpinned free drops now");
  // Released behind ticket 50 while the GPU frontier is 40: nothing is given back yet.
  const MemLinRel r = {50, lease, NULL, p, 5, 0, 0};
  CHECK(!memLinRelease(&k.L, &r, 40, mock_drop, mock_retired, &k), "queued");
  CHECK(k.taken[p] && k.ext_pins == 1 && k.L.nrel == 1, "pins held until done edit");
  CHECK(mock_alloc(&k, 5) == 8, "still no reuse of 3..7");
  mock_free(&k, 8, 5);
  memLinRetire(&k.L, 49, mock_drop, mock_retired, &k);
  CHECK(k.taken[p] && k.L.nrel == 1, "frontier 49 < 50: kept");
  memLinRetire(&k.L, 50, mock_drop, mock_retired, &k);
  CHECK(!k.taken[p] && !memLinIsZombie(&k.L, p) && k.ext_pins == 0 && k.L.nrel == 0 && k.L.live == 0 && k.L.zombie_drops == 5,
        "retired at the done edit: zombies dropped, extent unpinned");
  CHECK(mock_alloc(&k, 5) == 3, "pages recycled only now");

  // Two overlapping leases: the released one waits for the later one. A page the owner never frees is not dropped by a retire.
  Mock m; mock_init(&m);
  const uint32_t a = mock_alloc(&m, 4);
  const uint64_t l1 = mock_bind(&m, a, 4), l2 = mock_bind(&m, a + 1, 2);
  mock_free(&m, a, 2);   // a, a+1 freed; a+2, a+3 stay owned
  const MemLinRel r1 = {0, l1, NULL, a, 4, 0, 0}, r2 = {7, l2, NULL, a + 1, 2, 0, 0};
  CHECK(memLinRelease(&m.L, &r1, 5, mock_drop, mock_retired, &m), "done 0: retired at once");
  CHECK(!m.taken[a] && m.taken[a + 1] && m.taken[a + 2] && m.taken[a + 3], "a dropped; a+1 still pinned by l2; a+2/a+3 owned");
  CHECK(!memLinRelease(&m.L, &r2, 5, mock_drop, mock_retired, &m), "l2 waits for ticket 7");
  memLinRetire(&m.L, 7, mock_drop, mock_retired, &m);
  CHECK(!m.taken[a + 1] && m.taken[a + 2] && m.taken[a + 3] && m.ext_pins == 0 && m.drops == 2, "a+1 dropped at 7; owned pages kept");
  free(k.L.rel); free(m.L.rel);
}

// binding: exhaustive small mappings against an independent oracle, plus mutant negative controls
typedef uint32_t (*Classifier)(const MemLinPage *pg, uint32_t n, uint32_t ext);
static uint32_t real_classify(const MemLinPage *pg, uint32_t n, uint32_t ext) {
  MemLinearBinding b;
  return memLinClassify(VA0 + 0x100, (uint64_t)n * MEM_PAGE - 0x200, pg, n, ext, 8, &b);
}
// Mutant 1: contiguity as a sorted set (accepts a reordered page sequence).
static uint32_t mutant_sorted(const MemLinPage *pg, uint32_t n, uint32_t ext) {
  uint32_t lo = UINT32_MAX, hi = 0;
  for (uint32_t i = 0; i < n; i++) {
    if (!pg[i].reserved || !pg[i].gpu || pg[i].gpu - 1 >= 8 || pg[i].cpu != pg[i].gpu) return 1;
    lo = pg[i].gpu - 1 < lo ? pg[i].gpu - 1 : lo; hi = pg[i].gpu - 1 > hi ? pg[i].gpu - 1 : hi;
    for (uint32_t j = 0; j < i; j++) if (pg[j].gpu == pg[i].gpu) return 1;
  }
  return hi - lo + 1 == n && lo / ext == hi / ext ? MEM_LIN_OK : 1;
}
// Mutant 2: ignores the extent line.
static uint32_t mutant_no_extent(const MemLinPage *pg, uint32_t n, uint32_t ext) {
  (void)ext;
  for (uint32_t i = 0; i < n; i++) if (!pg[i].reserved || !pg[i].gpu || pg[i].gpu - 1 >= 8 || pg[i].cpu != pg[i].gpu) return 1;
  for (uint32_t i = 1; i < n; i++) if (pg[i].gpu != pg[0].gpu + i) return 1;
  return MEM_LIN_OK;
}
// Mutant 3: trusts the CPU mapping and ignores the GPU's.
static uint32_t mutant_cpu_only(const MemLinPage *pg, uint32_t n, uint32_t ext) {
  for (uint32_t i = 0; i < n; i++) if (!pg[i].reserved || !pg[i].cpu || pg[i].cpu - 1 >= 8) return 1;
  for (uint32_t i = 1; i < n; i++) if (pg[i].cpu != pg[0].cpu + i) return 1;
  return (pg[0].cpu - 1) / ext == (pg[0].cpu - 1 + n - 1) / ext ? MEM_LIN_OK : 1;
}
// The oracle, written independently: the bytes behind each guest granule, as the GPU and the CPU see them, must be
// dense page k = first + i of one extent.
static int oracle(const MemLinPage *pg, uint32_t n, uint32_t ext) {
  if (!pg[0].gpu || !pg[0].reserved) return 0;
  const uint32_t first = pg[0].gpu - 1;
  for (uint32_t i = 0; i < n; i++) {
    const uint32_t want = first + i;
    if (want >= 8 || want / ext != first / ext) return 0;
    if (!pg[i].reserved || pg[i].pending || pg[i].gpu != want + 1 || pg[i].cpu != want + 1) return 0;
  }
  return 1;
}
// Returns the number of disagreements with the oracle over every mapping of n <= 3 granules onto 8 pages (ext 4),
// each granule unmapped / mapped, CPU alias same / another page / none.
static uint32_t exhaustive(Classifier c, uint64_t *cases) {
  uint32_t bad = 0; *cases = 0;
  for (uint32_t n = 1; n <= 3; n++) {
    uint32_t total = 1; for (uint32_t i = 0; i < n; i++) total *= 9 * 3;
    for (uint32_t code = 0; code < total; code++) {
      MemLinPage pg[3]; uint32_t x = code;
      for (uint32_t i = 0; i < n; i++) {
        const uint32_t g = x % 9, cpu = x / 9 % 3; x /= 27;
        pg[i].gpu = g;   // 0 none, else page g - 1 + 1
        pg[i].cpu = cpu == 0 ? g : cpu == 1 ? (g % 8) + 1 : 0;
        pg[i].reserved = 1; pg[i].pending = 0;
      }
      ++*cases;
      if ((c(pg, n, 4) == MEM_LIN_OK) != oracle(pg, n, 4)) bad++;
    }
  }
  return bad;
}
static void linear_binding_exhaustive_small(void) {
  uint64_t cases = 0;
  const uint32_t bad = exhaustive(real_classify, &cases);
  CHECK(bad == 0, "memLinClassify disagrees with the oracle on %u of %llu small mappings", bad, (unsigned long long)cases);
  uint64_t c2;
  CHECK(exhaustive(mutant_sorted, &c2) > 0, "negative control: a reordered-sequence-as-contiguous mutant must be caught");
  CHECK(exhaustive(mutant_no_extent, &c2) > 0, "negative control: an extent-ignoring mutant must be caught");
  CHECK(exhaustive(mutant_cpu_only, &c2) > 0, "negative control: a CPU-mapping-only mutant must be caught");
  printf("  exhaustive: %llu small mappings agree with the oracle; 3/3 mutants caught\n", (unsigned long long)cases);
}

// texLinearElig
static TexDesc desc2d(uint32_t fmt, uint32_t w, uint32_t h, uint32_t mode) {
  return (TexDesc){.format = fmt, .dimension = 2, .width = w, .height = h, .depth = 1, .levels = 1, .slices = 1, .samples = 1, .mode = mode};
}
static uint32_t elig(const TexDesc *d, uint64_t va, uint32_t align, uint64_t *pitch, uint64_t *bytes) {
  TexLayout l; char why[96];
  if (texLayout(d, &l, why) != TEX_OK) { fprintf(stderr, "  (texLayout refused: %s)\n", why); return 0xffffffffu; }
  uint32_t r = 0xeeeeeeeeu;
  const int ok = texLinearElig(d, &l, va, align, pitch, bytes, &r);
  if (ok != (r == TEX_LIN_OK)) return 0xdddddddd;
  return r;
}
// Every texel of an accepted layout sits at y * pitch + x * bpp (texTexel), and the footprint is pitch * height.
static int texel_identity(const TexDesc *d, uint64_t pitch, uint32_t bpp) {
  TexLayout l;
  if (texLayout(d, &l, NULL) != TEX_OK) return 0;
  const uint32_t xs[3] = {0, d->width / 2, d->width - 1}, ys[3] = {0, d->height / 2, d->height - 1};
  for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++)
    if (texTexel(d, &l, 0, 0, xs[i], ys[j], 0) != (uint64_t)ys[j] * pitch + (uint64_t)xs[i] * bpp) return 0;
  return l.bytes == pitch * d->height;
}
static void linear_elig_accepts_live_layouts(void) {
  static const struct { uint32_t fmt, w, h, bpp; uint64_t va_off, pitch, bytes; const char *what; } c[] = {
    {41, 256, 256, 4, 0x1a00, 1024, 262144, "256x256 R32F"}, {54, 256, 256, 2, 0x1a00, 512, 131072, "256x256 R16F"},
    {16, 256, 256, 8, 0x1a00, 2048, 524288, "256x256 RG32F"}, {16, 64, 64, 8, 0x9a00, 512, 32768, "64x64 RG32F"},
    {36, 128, 128, 4, 0x1a00, 512, 65536, "128x128 RG16U"}, {2, 1, 1, 16, 0xfd00, 256, 256, "1x1 RGBA32F"},
    {42, 4, 4, 4, 0x0, 256, 1024, "4x4 R32U (linear)"}, {41, 4096, 1, 4, 0x0, 16384, 16384, "native 2D 4096x1 R32F"},
  };
  for (size_t i = 0; i < sizeof c / sizeof *c; i++) {
    const TexDesc d = desc2d(c[i].fmt, c[i].w, c[i].h, 0);
    uint64_t pitch = 0, bytes = 0;
    const uint32_t r = elig(&d, VA0 + c[i].va_off, 256, &pitch, &bytes);
    CHECK(r == TEX_LIN_OK && pitch == c[i].pitch && bytes == c[i].bytes, "%s: %s pitch=%llu bytes=%llu", c[i].what,
          texLinReasonName(r), (unsigned long long)pitch, (unsigned long long)bytes);
    CHECK(texel_identity(&d, pitch, c[i].bpp), "%s: texTexel == y*pitch + x*bpp and footprint == pitch*height", c[i].what);
    // The binding it would need: pages touched by the exact footprint.
    CHECK(memLinPageCount(VA0 + c[i].va_off, bytes) >= 1, "pages");
  }
  CHECK(memLinPageCount(VA0 + 0x1a00, 524288) == 9 && memLinPageCount(VA0 + 0x9a00, 32768) == 2 &&
        memLinPageCount(VA0 + 0x1a00, 32768) == 1 && memLinPageCount(VA0 + 0x1a00, 65536) == 2, "page counts");
  // Pitch is the guest's 256-byte rounded row: a 3-texel R32F row is 12 bytes, padded to 256.
  const TexDesc odd = desc2d(41, 3, 5, 0);
  uint64_t pitch = 0, bytes = 0;
  CHECK(elig(&odd, VA0, 256, &pitch, &bytes) == TEX_LIN_OK && pitch == 256 && bytes == 1280, "3x5 R32F: pitch 256");
}
static void linear_pitch_fmt42_2x2(void) {
  // A 256-byte R32_UINT allocation as the game has it: 2x2 in a 256-byte swizzle mode (tile mode 1), not linear.
  const TexDesc d = desc2d(42, 2, 2, 1);
  TexLayout l;
  CHECK(texLayout(&d, &l, NULL) == TEX_OK && l.bytes == 256 && l.mode == 1, "2x2 R32U mode 1 is a 256-byte layout (bytes=%llu)", (unsigned long long)l.bytes);
  uint64_t pitch = 1, bytes = 1;
  const uint32_t r = elig(&d, VA0 + 0xfd00, 256, &pitch, &bytes);
  CHECK(r == TEX_LIN_REJ_MODE && pitch == 0 && bytes == 0, "2x2 R32U tiled rejected as MODE, got %s", texLinReasonName(r));
}
static void linear_pitch_fmt41_4096x1(void) {
  // Native 1D 4096x1 R32F: the apparent height 1 does not make it a 2D texture.
  TexDesc d = desc2d(41, 4096, 1, 0);
  d.dimension = 1;
  const uint32_t r = elig(&d, VA0, 256, NULL, NULL);
  CHECK(r == TEX_LIN_REJ_DIM, "native 1D rejected as DIM, got %s", texLinReasonName(r));
}
static void linear_elig_negative_controls(void) {
  const uint64_t va = VA0 + 0x1a00;
  TexDesc d;
  d = desc2d(71, 256, 256, 0);   // BC1
  CHECK(elig(&d, va, 256, NULL, NULL) == TEX_LIN_REJ_FORMAT, "BC1 rejected");
  d = desc2d(98, 256, 256, 0);   // BC7
  CHECK(elig(&d, va, 256, NULL, NULL) == TEX_LIN_REJ_FORMAT, "BC7 rejected");
  d = desc2d(40, 256, 256, 0);   // D32_FLOAT
  CHECK(elig(&d, va, 256, NULL, NULL) == TEX_LIN_REJ_FORMAT || elig(&d, va, 256, NULL, NULL) == 0xffffffffu, "D32F rejected");
  d = desc2d(55, 256, 256, 0);   // D16_UNORM
  CHECK(elig(&d, va, 256, NULL, NULL) != TEX_LIN_OK, "D16 rejected");
  d = desc2d(115, 256, 256, 0);  // B4G4R4A4: renderable backing widened to RGBA8
  CHECK(elig(&d, va, 256, NULL, NULL) == TEX_LIN_REJ_FORMAT, "B4G4R4A4 rejected");
  d = desc2d(41, 256, 256, 0); d.levels = 2;
  CHECK(elig(&d, va, 256, NULL, NULL) == TEX_LIN_REJ_MIPS, "mips>1 rejected");
  d = desc2d(41, 256, 256, 0); d.slices = 2;
  CHECK(elig(&d, va, 256, NULL, NULL) == TEX_LIN_REJ_SLICES, "slices>1 rejected");
  d = desc2d(41, 64, 64, 0); d.dimension = 3; d.depth = 4;
  CHECK(elig(&d, va, 256, NULL, NULL) == TEX_LIN_REJ_DIM, "3D rejected");
  d = desc2d(41, 256, 256, 27); d.flags = 1;
  CHECK(elig(&d, va, 256, NULL, NULL) == TEX_LIN_REJ_MODE, "mode 27 rejected");
  d = desc2d(41, 256, 256, 9);
  CHECK(elig(&d, va, 256, NULL, NULL) == TEX_LIN_REJ_MODE || elig(&d, va, 256, NULL, NULL) == 0xffffffffu, "mode 9 rejected");
  d = desc2d(41, 256, 256, 0);
  CHECK(elig(&d, va + 0x80, 256, NULL, NULL) == TEX_LIN_REJ_VA_ALIGN, "unaligned offset rejected");
  CHECK(elig(&d, va + 0x100, 512, NULL, NULL) == TEX_LIN_REJ_VA_ALIGN, "offset aligned to 256 but not 512 rejected");
  d = desc2d(2, 1, 1, 0);        // pitch 256
  CHECK(elig(&d, VA0, 512, NULL, NULL) == TEX_LIN_REJ_PITCH_ALIGN, "pitch 256 with alignment 512 rejected");
  d = desc2d(41, 256, 256, 0);
  CHECK(elig(&d, va, 0, NULL, NULL) == TEX_LIN_REJ_ALIGN && elig(&d, va, 96, NULL, NULL) == TEX_LIN_REJ_ALIGN, "bad alignment rejected");
  CHECK(elig(&d, va, 16, NULL, NULL) == TEX_LIN_OK && elig(&d, va, 64, NULL, NULL) == TEX_LIN_OK, "smaller device alignments accepted");
  // A storage the caller hands with an unresolved mode, multisampling, and a missing layout.
  d = desc2d(41, 256, 256, 0); d.samples = 4;
  CHECK(elig(&d, va, 256, NULL, NULL) != TEX_LIN_OK, "msaa rejected");
  d = desc2d(41, 256, 256, 0);
  uint32_t r = 0;
  CHECK(!texLinearElig(&d, NULL, va, 256, NULL, NULL, &r) && r == TEX_LIN_REJ_DESC, "no layout rejected");
  // A layout of another description (bytes disagree) is caught.
  TexLayout l; const TexDesc small = desc2d(41, 128, 128, 0);
  CHECK(texLayout(&small, &l, NULL) == TEX_OK && !texLinearElig(&d, &l, va, 256, NULL, NULL, &r) && r == TEX_LIN_REJ_LAYOUT, "mismatched layout rejected");
  // Every rejection reason has a name.
  for (uint32_t i = 0; i < TEX_LIN_REJ_COUNT; i++) CHECK(strcmp(texLinReasonName(i), "?") != 0, "tex reason %u named", i);
  for (uint32_t i = 0; i < MEM_LIN_REJ_COUNT; i++) CHECK(strcmp(memLinReasonName(i), "?") != 0, "mem reason %u named", i);
  // Format class: ordinary colour formats yes, compressed / depth / stencil / widened no.
  uint32_t metal = 0;
  CHECK(texLinFormatOk(41, &metal) && metal == 55 && texLinFormatOk(54, &metal) && metal == 25 && texLinFormatOk(16, &metal) && metal == 105 &&
        texLinFormatOk(2, &metal) && metal == 125 && texLinFormatOk(36, &metal) && metal == 63 && texLinFormatOk(42, &metal) && metal == 53,
        "the six candidate formats map to R32F/R16F/RG32F/RGBA32F/RG16U/R32U");
  CHECK(!texLinFormatOk(71, NULL) && !texLinFormatOk(20, NULL) && !texLinFormatOk(45, NULL) && !texLinFormatOk(115, NULL) && !texLinFormatOk(67, NULL),
        "BC1 / D32S8 / D24S8 / B4G4R4A4 / RGB9E5 refused");
}

// Non-straddling physical allocator (memLinFindRun) & 32 MiB extent placement
static void linear_find_run_no_straddle(void) {
  enum { POOL_PGS = 2048 };
  uint8_t taken[POOL_PGS];
  const uint32_t exts[2] = {256, 512};
  for (int ei = 0; ei < 2; ei++) {
    const uint32_t ep = exts[ei];
    // Fill extent 0 up to ep - 7, leaving only 7 free pages before the extent boundary.
    memset(taken, 0, sizeof taken);
    memset(taken, 1, ep - 7);
    // no_straddle=0 puts a block of 9 pages (512 KiB RG32F) across the border -> CROSS_EXTENT.
    const uint32_t leg = memLinFindRun(taken, 0, POOL_PGS, 9, 1, ep, 0);
    CHECK(leg == ep - 7, "ep=%u legacy straddles at %u (got %u)", ep, ep - 7, leg);
    MemLinPage pg9[9]; MemLinearBinding b;
    uint32_t phys9[9]; run(phys9, leg, 9); rows(pg9, phys9, 9);
    CHECK(memLinClassify(VA0 + 0xb200, 524288, pg9, 9, ep, PHYS, &b) == MEM_LIN_REJ_CROSS_EXTENT,
          "ep=%u legacy 9-page run hits CROSS_EXTENT", ep);

    // No-straddle (no_straddle=1) skips the 7-page tail and starts cleanly at extent 1 -> MEM_LIN_OK.
    const uint32_t p9 = memLinFindRun(taken, 0, POOL_PGS, 9, 1, ep, 1);
    CHECK(p9 == ep, "ep=%u no-straddle 9-page run lands at %u (got %u)", ep, ep, p9);
    run(phys9, p9, 9); rows(pg9, phys9, 9);
    CHECK(memLinClassify(VA0 + 0xb200, 524288, pg9, 9, ep, PHYS, &b) == MEM_LIN_OK && b.extent == 1 && b.offset == 0xb200,
          "ep=%u no-straddle 9-page run binds cleanly (ext=%u off=0x%llx)", ep, b.extent, (unsigned long long)b.offset);
    memset(taken + p9, 1, 9);

    // A 64-page (4 MiB) ring buffer also lands inside a single extent (no straddling).
    const uint32_t p64 = memLinFindRun(taken, 0, POOL_PGS, 64, 1, ep, 1);
    CHECK(p64 == ep + 9 && p64 / ep == (p64 + 63) / ep, "ep=%u 64-page ring stays in extent 1 (got %u)", ep, p64);
    memset(taken + p64, 1, 64);

    // Tail hole reuse: a smaller 5-page request immediately reclaims the 7-page tail of extent 0.
    const uint32_t p5 = memLinFindRun(taken, 0, POOL_PGS, 5, 1, ep, 1);
    CHECK(p5 == ep - 7, "ep=%u 5-page run reclaims extent-0 tail %u (got %u)", ep, ep - 7, p5);

    // Exact full-extent allocation (n == ep): page 0 taken -> skips to extent 1 (aligned to ep).
    memset(taken, 0, sizeof taken);
    taken[0] = 1;
    const uint32_t pfull = memLinFindRun(taken, 0, POOL_PGS, ep, 1, ep, 1);
    CHECK(pfull == ep, "ep=%u full-extent run aligns to %u (got %u)", ep, ep, pfull);
    CHECK(memLinFindRun(taken, 0, POOL_PGS, ep, 1, ep, 0) == 1, "ep=%u legacy full-extent straddles at 1", ep);

    // Alignment > 1 (both <= ep and > ep) with no_straddle=1.
    memset(taken, 0, sizeof taken);
    memset(taken, 1, ep - 16);
    CHECK(memLinFindRun(taken, 0, POOL_PGS, 32, 16, ep, 1) == ep, "ep=%u align=16 jumps to next extent", ep);
    CHECK(memLinFindRun(taken, 0, POOL_PGS, 32, ep * 2, ep, 1) == ep * 2, "ep=%u align=2*ep jumps to 2*ep", ep);
    CHECK(memLinFindRun(taken, 3, POOL_PGS, 4, 8, ep, 1) == ep - 16, "ep=%u non-zero from skips taken to align=8", ep);
    memset(taken, 0, sizeof taken);
    CHECK(memLinFindRun(taken, 3, POOL_PGS, 4, 8, ep, 1) == 8, "ep=%u non-zero from rounds up to align=8", ep);

    // Fragmented fallback: only a cross-extent gap of 9 pages exists across [0, 2*ep) -> Pass 2 still succeeds.
    memset(taken, 1, 2 * ep);
    memset(taken + ep - 5, 0, 9);   // [ep - 5, ep + 4): 5 pages in ext 0 + 4 pages in ext 1
    const uint32_t pfb = memLinFindRun(taken, 0, 2 * ep, 9, 1, ep, 1);
    CHECK(pfb == ep - 5, "ep=%u fragmented pool falls back to cross-extent run at %u (got %u)", ep, ep - 5, pfb);
    CHECK(memLinFindRun(taken, 0, 2 * ep, 10, 1, ep, 1) == MEM_NONE, "ep=%u 10 pages cannot fit in 9-page hole", ep);

    // Oversized allocation (n > ep): goes straight to Pass 2 (first contiguous run).
    memset(taken, 0, sizeof taken);
    memset(taken, 1, 3);
    CHECK(memLinFindRun(taken, 0, POOL_PGS, ep + 10, 1, ep, 1) == 3, "ep=%u n > ep uses first free run at 3", ep);

    // Guard against degenerate args.
    CHECK(memLinFindRun(NULL, 0, ep, 1, 1, ep, 1) == MEM_NONE, "NULL taken");
    CHECK(memLinFindRun(taken, 0, ep, 0, 1, ep, 1) == MEM_NONE, "n == 0");
    CHECK(memLinFindRun(taken, 0, ep, 1, 0, ep, 1) == MEM_NONE, "align == 0");
    CHECK(memLinFindRun(taken, ep, 0, 1, 1, ep, 1) == MEM_NONE, "from > to");
  }
}

static void linear_binding_live_gta6_32mib_extents(void) {
  // Two cases from the game's linear heap at 0x8e0b8c0000: 1) 0x8e2a89b200 (256x256 RG32F, 512 KiB, 9 pages: phys 7933..7941) crossed 7936 = 31 * 256
  // (16 MiB Ext 30|31) 2) 0x8eb08a9a00 (4096x64 R8U,   256 KiB, 5 pages: phys 42238..42242) crossed 42240 = 165 * 256 (16 MiB Ext 164|165)
  MemLinPage pg9[9], pg5[5];
  uint32_t phys9[9], phys5[5];
  MemLinearBinding b;
  run(phys9, 7933, 9); rows(pg9, phys9, 9);
  CHECK(memLinClassify(0x8e2a89b200ull, 524288, pg9, 9, 256, PHYS, &b) == MEM_LIN_REJ_CROSS_EXTENT,
        "legacy 16 MiB extent rejects 0x8e2a89b200 as CROSS_EXTENT");
  CHECK(memLinClassify(0x8e2a89b200ull, 524288, pg9, 9, 512, PHYS, &b) == MEM_LIN_OK &&
        b.extent == 15 && b.first_page == 7933 && b.page_count == 9 && b.offset == (7933u % 512u) * MEM_PAGE + 0xb200ull,
        "32 MiB extent accepts 0x8e2a89b200 in extent 15 (ext=%u off=0x%llx)", b.extent, (unsigned long long)b.offset);

  run(phys5, 42238, 5); rows(pg5, phys5, 5);
  CHECK(memLinClassify(0x8eb08a9a00ull, 262144, pg5, 5, 256, PHYS, &b) == MEM_LIN_REJ_CROSS_EXTENT,
        "legacy 16 MiB extent rejects 0x8eb08a9a00 as CROSS_EXTENT");
  CHECK(memLinClassify(0x8eb08a9a00ull, 262144, pg5, 5, 512, PHYS, &b) == MEM_LIN_OK &&
        b.extent == 82 && b.first_page == 42238 && b.page_count == 5 && b.offset == (42238u % 512u) * MEM_PAGE + 0x9a00ull,
        "32 MiB extent accepts 0x8eb08a9a00 in extent 82 (ext=%u off=0x%llx)", b.extent, (unsigned long long)b.offset);
}

// SharedLinear-pinned pages must report aliased (memLinPagePinned) throughout pin -> release -> retire
static void linear_binding_pin_reports_aliased(void) {
  Mock k; mock_init(&k);
  const uint32_t p = mock_alloc(&k, 9);
  CHECK(p == 0, "alloc 9 pages (0x8e2a89b200 shape)");
  for (uint32_t i = 0; i < 9; i++) CHECK(!memLinPagePinned(&k.L, p + i), "unpinned page %u not aliased", i);
  CHECK(!memLinPagePinned(NULL, 0) && !memLinPagePinned(&k.L, k.L.phys_pages), "null / out-of-range page safe");

  // Pin lease 1 on pages [0..9): every page reports aliased; page 9 outside stays unaliased.
  const uint64_t l1 = mock_bind(&k, p, 9);
  for (uint32_t i = 0; i < 9; i++) CHECK(memLinPagePinned(&k.L, p + i), "pinned page %u reports aliased", i);
  CHECK(!memLinPagePinned(&k.L, p + 9), "adjacent unpinned page stays unaliased");

  // Overlapping lease 2 on pages [3..6): pin count reaches 2.
  const uint64_t l2 = mock_bind(&k, p + 3, 3);
  CHECK(k.pin[p + 3] == 2 && k.pin[p + 5] == 2, "overlapping leases increment pin count");

  // Release l1 behind future ticket 20 (frontier 10): still pinned & aliased until GPU retires it.
  const MemLinRel r1 = {20, l1, NULL, p, 9, 0, 0};
  CHECK(!memLinRelease(&k.L, &r1, 10, mock_drop, mock_retired, &k), "l1 queued behind ticket 20");
  for (uint32_t i = 0; i < 9; i++) CHECK(memLinPagePinned(&k.L, p + i), "queued unretired page %u stays aliased", i);

  // Frontier advances to 20 -> l1 retires: pages outside l2 unpin; pages [3..6) remain aliased by l2.
  memLinRetire(&k.L, 20, mock_drop, mock_retired, &k);
  for (uint32_t i = 0; i < 3; i++) CHECK(!memLinPagePinned(&k.L, p + i), "page %u unaliased after l1 retire", i);
  for (uint32_t i = 3; i < 6; i++) CHECK(memLinPagePinned(&k.L, p + i), "page %u still aliased by l2", i);
  for (uint32_t i = 6; i < 9; i++) CHECK(!memLinPagePinned(&k.L, p + i), "page %u unaliased after l1 retire", i);

  // Release l2 at done <= frontier -> retires immediately -> all pages unaliased.
  const MemLinRel r2 = {20, l2, NULL, p + 3, 3, 0, 0};
  CHECK(memLinRelease(&k.L, &r2, 20, mock_drop, mock_retired, &k), "l2 retired immediately");
  for (uint32_t i = 0; i < 9; i++) CHECK(!memLinPagePinned(&k.L, p + i), "page %u unaliased after all leases retire", i);
  free(k.L.rel);
}

int main(void) {
  static const struct { const char *name; void (*fn)(void); } t[] = {
    {"linear_binding_5_pages_same_extent", linear_binding_5_pages_same_extent},
    {"linear_binding_3_pages_r16", linear_binding_3_pages_r16},
    {"linear_binding_cross_extent", linear_binding_cross_extent},
    {"linear_binding_scatter", linear_binding_scatter},
    {"linear_binding_permutation", linear_binding_permutation},
    {"linear_binding_cpu_gpu_disagree", linear_binding_cpu_gpu_disagree},
    {"linear_binding_remap_aba", linear_binding_remap_aba},
    {"linear_binding_unmapped_last_page", linear_binding_unmapped_last_page},
    {"linear_binding_page_pin_blocks_recycle", linear_binding_page_pin_blocks_recycle},
    {"linear_binding_exhaustive_small", linear_binding_exhaustive_small},
    {"linear_elig_accepts_live_layouts", linear_elig_accepts_live_layouts},
    {"linear_pitch_fmt42_2x2", linear_pitch_fmt42_2x2},
    {"linear_pitch_fmt41_4096x1", linear_pitch_fmt41_4096x1},
    {"linear_elig_negative_controls", linear_elig_negative_controls},
    {"linear_find_run_no_straddle", linear_find_run_no_straddle},
    {"linear_binding_live_gta6_32mib_extents", linear_binding_live_gta6_32mib_extents},
    {"linear_binding_pin_reports_aliased", linear_binding_pin_reports_aliased},
  };
  for (size_t i = 0; i < sizeof t / sizeof *t; i++) {
    const int f0 = g_fail;
    t[i].fn();
    printf("%s %s\n", g_fail == f0 ? "PASS" : "FAIL", t[i].name);
  }
  printf("test_linear_binding: %d checks passed, %d failed\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}
