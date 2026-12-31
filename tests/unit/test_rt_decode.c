// Run the shared decoder in include/xn_rt.h as C.
//   1. Round trip vs the export path: for every distinct writable twin layout of the v5 trace (tests/fixtures/mc2/rt/
//      v5_writable_layouts.txt) and a synthetic sweep of every tile mode x element size x 2D/array/3D x mips, a random
//      image is tiled by texTile (the export's CPU reference: the same equations as tex_convert). Every checked byte
//      offset must decode to the element byte the export wrote there, and every offset that does not decode must be a
//      byte the export never writes (A/B sentinel buffers). Eligible layouts: all offsets up to 1 MiB, else 1 MiB of
//      boundary offsets plus 300k random ones. Ineligible layouts are listed with their reason.
//   2. Gather: random accesses (1..16 bytes, any alignment) through xn_rt_gather equal the exported bytes.
//   3. Single-copy atomicity: texels read while a writer moves forward (monotone versions); every multi-texel access
//      is all one version or reported torn. --neg: one unguarded pass returns mixed versions.
//   4. SIMD-group vote emulation of g_rx_bit (readthrough.c): never a wrong answer for an active lane, under random
//      active masks and clustered pages. --neg: a broadcast from fixed lane 0 is wrong when lane 0 is inactive.
//   5. API order (09 E1/R4): xnRtApply sets every page of an added entry (the last one too), a ClearReadThrough
//      leaves no bit on the dropped twin's pages except pages another entry holds, overlap is refused.
//      --neg: planted faults (entry's last page missing, clear skipped, stale bit kept) are caught.
//   6. POISON-COMPARE emulation (readthrough.c rxPSlot / g_rx_pc with xn_rt_pslot, the shared rule): guest memory with
//      256 B-aligned poisoned footprints, random sites of every poison kind (global x1..x4, buffer x1..x4 strided or cut
//      by the range, scalar, 16-bit, 8-bit) near footprint edges, in clusters of 1..8 whose hits are ORed; every site that read
//      a poisoned byte must reach the full check (cluster hit and own slot rule). Formatted sites (kind 2: 1, 2, 4, 8,
//      12, 16-byte elements, step 4 or a stride, unaligned starts, first / room) model g_fetch's reads and
//      g_rx_fpoison's rule (readthrough.c rxPoisonFmtText, mirrored line by line in pz_frule). --neg: last word only,
//      16-bit skipped, cluster OR dropped, formatted strided first/last only, formatted contiguous last word not the
//      last byte's, 8-bit compared at the wrong parity (each must miss). An 8-bit load compares its byte against the
//      sentinel's byte at its address parity: all 256 values x both parities, with a sentinel-valued neighbour, hit iff
//      the byte is the sentinel's (pz_bytes). Wide scalar loads (s_load x8 / x16, 32 / 64 B at any 4-aligned address)
//      hit on their first or last word only (footprints are 256 B aligned and sized): neg 7, last word only.
// Exit 0 pass; with --neg: 1 and "rt_decode --neg: ALL n/n planted faults caught".
#include "tex.h"
#include "tex_rt.h"
#include "xn_rt.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ---- the twin as the test models it: per (level, slice/depth) linear images of element bits
typedef struct {
  const TexDesc *d;
  uint8_t **img;   // [level * nz + z] rows of w << e bytes; 3D: z = depth slice
  uint32_t nz, e;
  uint64_t version;  // atomicity model: texel value depends on the version
  int writer;        // 1: version moves forward with probability 1/3 after each texel read
} Model;
static Model g_m;
static uint64_t g_rng = 0x9e3779b97f4a7c15ull;
static uint32_t rnd(void) { g_rng ^= g_rng << 13; g_rng ^= g_rng >> 7; g_rng ^= g_rng << 17; return (uint32_t)(g_rng >> 11); }
static void cpu_texel(const XnRtTwin *t, const uint *c, uint *b) {
  const TexDesc *d = g_m.d;
  uint32_t w = d->width >> c[3] ? d->width >> c[3] : 1, es = 1u << t->e;
  const uint8_t *row = g_m.img[c[3] * g_m.nz + c[2]] + ((uint64_t)c[1] * w + c[0]) * es;
  b[0] = b[1] = b[2] = b[3] = 0;
  memcpy(b, row, es);
  if (g_m.writer) {
    b[0] ^= (uint32_t)g_m.version * 0x9e3779b1u;  // a distinct value per version (monotone: no ABA)
    if (rnd() % 3 == 0) g_m.version++;
  }
}
#define XN_RT_TEXEL(t, c, b) cpu_texel(t, c, b)
#define XN_RT_DEV const
#define XN_RT_THR
XN_RT_FUNCS
#undef XN_RT_DEV
#undef XN_RT_THR

static int g_neg, g_fail;
#define FAIL(...) do { printf("FAIL " __VA_ARGS__); printf("\n"); g_fail++; } while (0)

static int fmt_class(uint32_t format) {
  TexFormat f;
  char why[96];
  if (texFormat(format, &f, why) != TEX_OK) return -1;
  return xnRtFormatClass(f.metal, f.metal_uint, f.bytes, f.planes, f.compressed);
}
typedef struct { uint64_t layouts, eligible, bytes_checked, eligible_twins, twins, eligible_bytes, all_bytes; } Stats;
// One layout: returns 1 eligible+checked, 0 ineligible (why), -1 failure.
static int round_trip(const TexDesc *d, int full_limit_mib, char why[96]) {
  XnRtPlane p;
  if (texRtPlane(d, 0, &p, why) != TEX_OK) return 0;
  int cls = fmt_class(d->format);
  if (cls < 0) { snprintf(why, 96, "format %u: no uint view / not one-plane depth", d->format); return 0; }
  if (d->samples > 1) { snprintf(why, 96, "MSAA"); return 0; }
  if (d->dimension == 1) { snprintf(why, 96, "1D"); return 0; }
  XnRtTwin t;
  if (!xnRtBuildEntry(&p, (uint32_t)cls, &t, why)) return 0;
  TexLayout l;
  if (texLayout(d, &l, why) != TEX_OK) return -1;
  t.va = 0, t.end = l.bytes;
  uint8_t *A = malloc(l.bytes), *B = malloc(l.bytes);
  memset(A, 0x00, l.bytes), memset(B, 0xff, l.bytes);
  const uint32_t d3 = d->dimension == 3, nz = d3 ? d->depth : d->slices;
  uint8_t **img = calloc((size_t)d->levels * nz, sizeof *img);
  for (uint32_t k = 0; k < d->levels; k++) {
    uint32_t w = d->width >> k ? d->width >> k : 1, h = d->height >> k ? d->height >> k : 1, dz = d3 ? (d->depth >> k ? d->depth >> k : 1) : 1;
    size_t row = (size_t)w << p.e;
    if (d3) {
      uint8_t *v = malloc(row * h * dz);
      for (size_t i = 0; i < row * h * dz; i++) v[i] = (uint8_t)rnd();
      for (uint32_t z = 0; z < dz; z++) img[k * nz + z] = v + row * h * z;
      if (texTile(d, &l, 0, k, v, row, A) || texTile(d, &l, 0, k, v, row, B)) { snprintf(why, 96, "texTile level %u", k); return -1; }
    } else
      for (uint32_t s = 0; s < d->slices; s++) {
        uint8_t *v = malloc(row * h);
        for (size_t i = 0; i < row * h; i++) v[i] = (uint8_t)rnd();
        img[k * nz + s] = v;
        if (texTile(d, &l, 0, s * d->levels + k, v, row, A) || texTile(d, &l, 0, s * d->levels + k, v, row, B)) { snprintf(why, 96, "texTile sub %u", s * d->levels + k); return -1; }
      }
  }
  g_m = (Model){.d = d, .img = img, .nz = nz, .e = p.e};
  uint64_t checked = 0;
  int bad = 0;
  const uint64_t lim = (uint64_t)full_limit_mib << 20;
  for (uint64_t i = 0, n = l.bytes <= lim ? l.bytes : lim + 300000; i < n && bad < 4; i++) {
    uint64_t o = l.bytes <= lim ? i : i < lim / 2 ? i : i < lim ? l.bytes - (lim - i) : (((uint64_t)rnd() << 21) ^ rnd()) % l.bytes;
    uint c[5];
    uint got = xn_rt_decode(&t, o, c);
    if (got) {
      uint32_t w = d->width >> c[3] ? d->width >> c[3] : 1;
      uint8_t want = img[c[3] * nz + c[2]][(((uint64_t)c[1] * w + c[0]) << p.e) + c[4]];
      if (A[o] != B[o] || A[o] != want) { FAIL("fmt %u mode %u %ux%ux%u L%u S%u: offset %llu decodes to (%u,%u,%u) L%u b%u = %02x, export wrote %02x/%02x", d->format, d->mode, d->width, d->height, d->depth, d->levels, d->slices, (unsigned long long)o, c[0], c[1], c[2], c[3], c[4], want, A[o], B[o]); bad++; }
    } else if (A[o] == B[o]) { FAIL("fmt %u mode %u %ux%u: offset %llu not decoded but the export wrote it", d->format, d->mode, d->width, d->height, (unsigned long long)o); bad++; }
    checked++;
  }
  // gather: random accesses equal the exported bytes
  for (int q = 0; q < 2000 && !bad; q++) {
    static const uint32_t ns[6] = {1, 2, 4, 8, 12, 16};
    uint32_t n = ns[rnd() % 6];
    if (l.bytes < 32) break;
    uint64_t o = (((uint64_t)rnd() << 20) ^ rnd()) % (l.bytes - 16);
    if (rnd() & 1) o &= ~(uint64_t)(n < 4 ? n - 1 : 3);
    uint m[5] = {0}, out[5];
    memcpy(m, A + (o & ~3ull), 20 <= l.bytes - (o & ~3ull) ? 20 : (size_t)(l.bytes - (o & ~3ull)));
    uint r = xn_rt_gather(&t, o, n, m, out);
    if (r > XN_RT_ROUNDS) { FAIL("gather torn with no writer"); bad++; }
    if (memcmp((uint8_t *)out + (o & 3), A + o, n)) { FAIL("fmt %u mode %u: gather of %u bytes at %llu differs from the export", d->format, d->mode, n, (unsigned long long)o); bad++; }
  }
  for (uint32_t k = 0; k < d->levels; k++) {
    if (d3) free(img[k * nz]);
    else for (uint32_t s = 0; s < d->slices; s++) free(img[k * nz + s]);
  }
  free(img), free(A), free(B);
  if (bad) return -1;
  snprintf(why, 96, "%llu offsets", (unsigned long long)checked);
  return 1;
}

// 3. Atomicity under a forward-moving writer (R16 2304x576 mode 2, the top hit twin).
static void atomicity(void) {
  TexDesc d = {.format = 54, .dimension = 2, .width = 256, .height = 64, .depth = 1, .levels = 1, .slices = 1, .samples = 1, .mode = 2};
  XnRtPlane p; char why[96]; XnRtTwin t; TexLayout l;
  if (texRtPlane(&d, 0, &p, why) || !xnRtBuildEntry(&p, XN_RT_F_BITS, &t, why) || texLayout(&d, &l, why)) { FAIL("atomicity setup: %s", why); return; }
  t.va = 0, t.end = l.bytes;
  uint8_t *v = malloc((size_t)256 * 64 * 2);
  for (size_t i = 0; i < (size_t)256 * 64 * 2; i++) v[i] = (uint8_t)rnd();
  uint8_t *img[1] = {v};
  g_m = (Model){.d = &d, .img = img, .nz = 1, .e = p.e, .writer = 1};
  unsigned mixed_guarded = 0, torn = 0, mixed_neg = 0, multi = 0;
  for (int q = 0; q < 200000; q++) {
    uint64_t o = (rnd() % (uint32_t)(l.bytes - 8)) & ~7ull;
    uint32_t n = (rnd() & 1) ? 8 : 4;
    uint m[5] = {0}, out[5] = {0}, c[5];
    // Which version did each texel of the result come from? Recompute candidates per version after the fact.
    uint64_t v0 = g_m.version;
    uint r = g_neg ? 1u : xn_rt_gather(&t, o, n, m, out);
    if (g_neg) { (void)xn_rt_fill(&t, o, n, out); }
    uint64_t v1 = g_m.version;
    // the result is consistent iff some version vv in [v0, v1] explains every texel of the access
    int ok_any = 0, texels = 0;
    for (uint64_t vv = v0; vv <= v1 && !ok_any; vv++) {
      int ok = 1;
      texels = 0;
      for (uint32_t i = 0; i < n; i += 2) {
        if (!xn_rt_decode(&t, o + i, c)) continue;
        texels++;
        uint16_t base;
        memcpy(&base, v + ((uint64_t)c[1] * 256 + c[0]) * 2, 2);
        uint16_t want = (uint16_t)(base ^ ((uint32_t)vv * 0x9e3779b1u));
        uint16_t got;
        memcpy(&got, (uint8_t *)out + i, 2);
        if (got != want) ok = 0;
      }
      ok_any = ok;
    }
    if (texels > 1) multi++;
    if (!ok_any) {
      if (g_neg) mixed_neg++;
      else if (r > XN_RT_ROUNDS) torn++;
      else mixed_guarded++;
    }
  }
  free(v);
  g_m.writer = 0;
  printf("atomicity: %u multi-texel accesses; guarded mixed %u, reported torn %u%s\n", multi, mixed_guarded, torn, g_neg ? "" : "");
  if (g_neg) printf("  neg (one unguarded pass): mixed results %u\n", mixed_neg);
  if (!g_neg && mixed_guarded) FAIL("atomicity: %u multi-texel accesses returned mixed versions without a torn report", mixed_guarded);
  if (g_neg && !mixed_neg) FAIL("atomicity --neg: an unguarded pass never mixed versions (model too weak)");
}

// 4. The vote of g_rx_bit, emulated: lanes are active by mask; simd_broadcast_first = the lowest active lane.
static int vote_lookup(const uint32_t *sum, const uint32_t *l1, uint32_t pg) {
  return pg != ~0u && (sum[pg >> 10] >> ((pg >> 5) & 31) & 1) && (l1[pg >> 5] >> (pg & 31) & 1);
}
static void vote(void) {
  enum { PAGES = 1u << 16 };
  uint32_t *l1 = calloc(PAGES / 32, 4), *sum = calloc(PAGES / 1024, 4);
  for (uint32_t i = 0; i < PAGES / 32; i++) if (rnd() % 4 == 0) l1[i] = rnd() & rnd();
  for (uint32_t i = 0; i < PAGES / 32; i++) if (l1[i]) sum[i >> 5] |= 1u << (i & 31);
  unsigned wrong = 0, neg_wrong = 0, groups = 200000;
  for (unsigned g = 0; g < groups; g++) {
    uint32_t active = rnd() | (rnd() % 3 == 0 ? 0 : rnd());
    if (!active) active = 1u << (rnd() & 31);
    if (rnd() % 4 == 0) active &= ~1u;  // lane 0 inactive
    if (!active) active = 2;
    uint32_t pg[32], base = rnd() % PAGES;
    for (int i = 0; i < 32; i++) {
      uint32_t kind = rnd() % 8;
      pg[i] = kind < 5 ? base : kind < 7 ? (base + (rnd() % 2048)) % PAGES : (rnd() % 9 == 0 ? ~0u : rnd() % PAGES);
    }
    int first = __builtin_ctz(active);
    // as readthrough.c g_rx_bit: wi, l = broadcast_first(wi), v loaded by the first lane, broadcast, select
    uint32_t wi_first = pg[first] == ~0u ? ~0u : pg[first] >> 10, v = wi_first != ~0u ? sum[wi_first] : 0;
    uint32_t wi_lane0 = pg[0] == ~0u ? ~0u : pg[0] >> 10, v0 = (active & 1) && wi_lane0 != ~0u ? sum[wi_lane0] : 0;  // neg: fixed lane 0
    for (int i = 0; i < 32; i++) {
      if (!(active >> i & 1)) continue;
      uint32_t wi = pg[i] == ~0u ? ~0u : pg[i] >> 10;
      int want = vote_lookup(sum, l1, pg[i]);
      int got = 0, gotn = 0;
      if (wi != ~0u) {
        uint32_t sw = wi == wi_first ? v : sum[wi];
        got = (sw >> ((pg[i] >> 5) & 31) & 1) && (l1[pg[i] >> 5] >> (pg[i] & 31) & 1);
        uint32_t swn = wi == wi_lane0 ? v0 : sum[wi];
        gotn = (swn >> ((pg[i] >> 5) & 31) & 1) && (l1[pg[i] >> 5] >> (pg[i] & 31) & 1);
      }
      wrong += got != want;
      neg_wrong += gotn != want;
    }
  }
  free(l1), free(sum);
  printf("vote: %u groups, wrong answers %u (neg fixed-lane-0 broadcast: %u)\n", groups, wrong, neg_wrong);
  if (wrong) FAIL("vote emulation: %u wrong answers", wrong);
  if (g_neg && !neg_wrong) FAIL("vote --neg: fixed lane 0 never wrong");
}

// 6. (v-c) descriptor-level range check: an access through a descriptor that xn_rt_range_clean calls clean never touches
// a page with a bit; and clean is exact (no page of the range has a bit). neg: (a) a scan of the first page only;
// (b) a stale summary (an L1 word set with its summary bit clear) both make a set page's access skip its check.
static uint first_page_only(const uint *R, ulong e0, ulong n) { (void)n; uint p = (uint)((e0 - XN_RT_BASE_VA) >> 12); return ((R[XN_RT_L1_AT + (p >> 5)] >> (p & 31)) & 1u) == 0u; }
static XnRtTwin ent(uint32_t id, uint64_t va, uint64_t bytes);
static void desc_check(int neg_mode) {
  void *mem = calloc(1, (size_t)XN_RT_BUF_BYTES);
  XnRtState s;
  xnRtStateInit(&s, mem);
  char why[96];
  const uint64_t B0 = 0x8a00000000ull;
  XnRtTwin e[64];
  uint32_t ne = 0;
  uint64_t at = B0;
  for (uint32_t i = 0; i < 64; i++) {  // twins of 256 B .. 4 MiB with gaps, many sharing pages with their neighbours
    uint64_t bytes = (uint64_t)256 << (rnd() % 15);
    at += (rnd() % 4) * 256 + (rnd() % 3 == 0 ? (uint64_t)(rnd() % 64) << 12 : 0);
    e[ne] = ent(i + 1, at, bytes); at += bytes; ne++;
  }
  if (!xnRtApply(&s, e, ne, NULL, 0, 0, why)) { FAIL("desc: apply %s", why); xnRtStateFree(&s); free(mem); return; }
  uint32_t *W = (uint32_t *)mem;
  if (neg_mode == 2)  // stale summary: clear every summary bit
    for (uint32_t k = 0; k < XN_RT_SUM_WORDS; k++) W[XN_RT_SUM_AT + k] = 0;
  unsigned broken = 0;  // the invariant the scan relies on: every non-zero L1 word has its summary bit
  for (uint32_t wd = 0; wd < XN_RT_L1_WORDS; wd++) if (W[XN_RT_L1_AT + wd] && !((W[XN_RT_SUM_AT + (wd >> 5)] >> (wd & 31)) & 1u)) broken++;
  unsigned skipped_set = 0, clean = 0, inexact = 0, descs = 200000;
  for (unsigned q = 0; q < descs; q++) {
    uint64_t n = (uint64_t)1 + (rnd() % 3 == 0 ? rnd() % (16u << 20) : rnd() % (1u << 16));
    uint64_t base = B0 + ((((uint64_t)rnd() << 11) ^ rnd()) % (at - B0 + (8u << 20)));
    uint c = neg_mode == 1 ? first_page_only(W, base, n) : xn_rt_range_clean(W, base, n);
    uint32_t set = xnRtPagesSet(&s, base, base + n);
    if (c) clean++;
    if (!neg_mode && (c != 0) != (set == 0)) inexact++;
    if (c) for (int a = 0; a < 4; a++) {  // accesses through it (inside the range): skipped; must not touch a set page
      uint64_t off = (((uint64_t)rnd() << 11) ^ rnd()) % n, span = 1 + rnd() % 16;
      if (off + span > n) span = n - off;
      if (xnRtPagesSet(&s, base + off, base + off + span)) skipped_set++;
    }
  }
  xnRtStateFree(&s);
  free(mem);
  printf("desc check%s: %u descriptors, %u clean; accesses skipped on a set page %u; inexact %u; summary invariant broken %u\n",
         neg_mode == 1 ? " (neg: first page only)" : neg_mode == 2 ? " (neg: stale summary)" : "", descs, clean, skipped_set, inexact, broken);
  if (!neg_mode && (skipped_set || inexact || broken)) FAIL("desc check: %u skipped on set pages, %u inexact, %u summary breaks", skipped_set, inexact, broken);
  if (neg_mode && !skipped_set) FAIL("desc check neg %d: no access skipped on a set page (fault not caught)", neg_mode);
}

// 5. The executor API order.
// ---- 6. POISON-COMPARE: neg 0 the real rule; 1 last word only; 2 16-bit skipped; 3 the cluster OR dropped; 4 formatted
// strided: first and last word only; 5 formatted contiguous: the last word at + 4 (n/4 - 1) (not the last byte's);
// 6 8-bit: the byte compared against the even-address sentinel byte at both parities; 7 a wide scalar load (x8 / x16,
// readthrough.c rxPSlotSpan): its last word only
#define PZ_BYTES (1u << 20)
static uint8_t g_pz[PZ_BYTES], g_pzin[PZ_BYTES];  // memory; 1: byte inside a poisoned footprint
static uint32_t pz_word(uint32_t a) { uint32_t w; memcpy(&w, &g_pz[a], 4); return w; }
static uint pz_rule(int neg, uint kind, uint n, uint contig, const uint *r) {
  if (neg == 1 && kind == 0u) { uint last = r[n - 1]; return last == XN_RT_POISON; }
  if (neg == 2 && kind == 1u) return 0u;
  if (neg == 6 && kind == 3u) return xn_rt_pslot(3u, 1u, 0u, r[0], 0u, 0u, 0u);
  if (kind == 4u) return neg == 7 ? r[1] == XN_RT_POISON : xn_rt_pslot(0u, 2u, 1u, r[0], r[1], 0u, 0u);  // rxPSlotSpan: first | last
  return xn_rt_pslot(kind, n, contig, r[0], r[1], r[2], r[3]);
}
// g_rx_fpoison (readthrough.c rxPoisonFmtText) on the model memory: n element bytes at `at`, step, first, room.
static uint pz_frule(int neg, uint32_t at, uint n, uint step, int first, uint room) {
  if (n == 0u || !(first || n <= room)) return 0u;
  if (n == 1u) return g_pz[at] == ((at & 1u) && neg != 6 ? 0x7fu : 0xd3u);
  if (n == 2u) { uint16_t x; memcpy(&x, &g_pz[at & ~1u], 2); return x == (XN_RT_POISON & 0xffffu); }
  if (step == 4u) {
    uint32_t last = neg == 5 ? at + 4u * (n / 4u - 1u) : at + n - 1u;
    return pz_word(at & ~3u) == XN_RT_POISON || pz_word(last & ~3u) == XN_RT_POISON;
  }
  uint h = 0;
  for (uint k = 0; k < n / 4u; k++) {
    if (neg == 4 && k != 0u && k != n / 4u - 1u) continue;
    h |= pz_word((at + k * step) & ~3u) == XN_RT_POISON;
  }
  return h;
}
// The 8-bit rule exhaustively: every byte value at both parities, its neighbours the sentinel's bytes or anything; a hit
// iff the byte is the sentinel's byte at its parity (vector kind 3 through xn_rt_pslot, formatted 1-byte through pz_frule).
static void pz_bytes(void) {
  unsigned bad = 0, hits = 0;
  for (uint v = 0; v < 256u; v++)
    for (uint par = 0; par < 2u; par++)
      for (uint nb = 0; nb < 2u; nb++) {
        const uint32_t at = 4096u + 2u + par;  // inside one word: at - 1 and at + 1 are its neighbours
        uint32_t w = nb ? XN_RT_POISON : 0x01020304u;
        memcpy(&g_pz[at & ~3u], &w, 4);
        g_pz[at] = (uint8_t)v;
        const uint want = v == ((XN_RT_POISON >> (8u * (at & 3u))) & 0xffu);
        const uint r1[4] = {v, at & 1u, 0, 0}, r2[4] = {(uint)(int)(int8_t)v, at & 1u, 0, 0};
        uint got = pz_rule(0, 3u, 1u, 0u, r1), gs = pz_rule(0, 3u, 1u, 0u, r2), gf = pz_frule(0, at, 1u, 4u, 1, 0u);
        bad += got != want || gs != want || gf != want;
        hits += want;
      }
  printf("poison 8-bit: 256 values x 2 parities x 2 neighbourhoods, %u hits, %u wrong\n", hits, bad);
  if (bad) FAIL("poison 8-bit: %u byte rule results wrong", bad);
}
static void poison_check(int neg) {
  // footprints: 256 B-aligned, 256 B .. 16 KiB, disjoint, ~40% of memory
  memset(g_pzin, 0, sizeof g_pzin);
  for (uint32_t a = 0; a < PZ_BYTES; a += 4) { uint32_t w = rnd(); if (w == XN_RT_POISON) w ^= 1u; memcpy(&g_pz[a], &w, 4); }
  uint32_t edges[4096], ne = 0;
  for (uint32_t a = 4096; a + 16384 < PZ_BYTES && ne + 2 <= 4096;) {
    uint32_t len = 256u * (1u + rnd() % 64u);
    for (uint32_t b = a; b < a + len; b += 4) { uint32_t w = XN_RT_POISON; memcpy(&g_pz[b], &w, 4); memset(&g_pzin[b], 1, 4); }
    edges[ne++] = a, edges[ne++] = a + len;
    a += len + 256u * (1u + rnd() % 96u);
  }
  // a few non-poisoned words that equal the sentinel (false positives: harmless, counted)
  for (int k = 0; k < 64; k++) { uint32_t a = (rnd() % (PZ_BYTES - 64)) & ~3u; if (!g_pzin[a]) { uint32_t w = XN_RT_POISON; memcpy(&g_pz[a], &w, 4); } }
  unsigned sites = 0, truth = 0, missed = 0, fp = 0, clusters = 0, fired = 0;
  for (int cl = 0; cl < 200000; cl++) {
    unsigned ns = 1u + rnd() % 8u, h = 0;
    struct { uint kind, n, contig, r[4], truth, fs, fr; uint32_t fa; int ff; } sl[8];
    for (unsigned j = 0; j < ns; j++) {
      // near a footprint edge 3/4 of the time, else anywhere
      uint32_t at = (rnd() & 3u) ? edges[rnd() % ne] + (uint32_t)((int)(rnd() % 129u) - 64) : rnd() % (PZ_BYTES - 2048);
      if (at > PZ_BYTES - 2048) at = PZ_BYTES - 2048;
      uint kind = (rnd() % 5u == 0u) ? 1u : (rnd() % 6u == 0u) ? 3u : (rnd() % 6u == 0u) ? 4u : 0u, n = 1u + rnd() % 4u, form = rnd() % 3u;  // form 0 global, 1 buffer, 2 scalar
      uint contig = form != 1u, t = 0, r[4] = {0, 0, 0, 0}, fs = 0, fr = 0;
      int ff = 0;
      if (rnd() % 4u == 0u) {  // formatted (g_fetch's reads): 1 byte; 2: the half at at & ~1; >= 4: words at + k * step
        static const uint nbs[6] = {1, 2, 4, 8, 12, 16}, steps[6] = {4, 4, 4, 8, 16, 256};
        uint nb = nbs[rnd() % 6u];
        fs = steps[rnd() % 6u], fr = rnd() % 24u, ff = (int)(rnd() & 1u), kind = 2u, n = nb;
        if (!(ff || nb <= fr)) t = 0;  // nothing read
        else if (nb == 1u) t = g_pzin[at];
        else if (nb == 2u) t = g_pzin[at & ~1u] | g_pzin[(at & ~1u) + 1u];
        else if (fs == 4u) for (uint32_t b = at; b < at + nb; b++) t |= g_pzin[b];  // contiguous: the element's bytes
        else for (uint k = 0; k < nb / 4u; k++) t |= g_pzin[(at + k * fs) & ~3u];  // g_word: the aligned word
      } else if (kind == 4u) {  // a wide scalar load: 8 or 16 contiguous words; the rule sees its first and last word
        uint32_t a = at & ~3u;
        n = (rnd() & 1u) ? 16u : 8u, contig = 1u;
        for (uint k = 0; k < n; k++) t |= g_pzin[a + 4u * k];
        r[0] = pz_word(a), r[1] = pz_word(a + 4u * (n - 1u));
      } else if (kind == 3u) {  // an 8-bit load: zero- or sign-extended byte; r[1] = its address's low bit (the site's)
        r[0] = (rnd() & 1u) ? (uint)g_pz[at] : (uint)(int)(int8_t)g_pz[at];
        r[1] = at & 1u;
        t = g_pzin[at];
        n = 1u, contig = 0u;
      } else if (kind == 1u) {  // a 16-bit load: the site floors to 2 (b.at & ~1); zero- or sign-extended
        uint32_t a = at & ~1u;
        uint16_t x; memcpy(&x, &g_pz[a], 2);
        r[0] = (rnd() & 1u) ? (uint)x : (uint)(int)(int16_t)x;
        t = g_pzin[a] | g_pzin[a + 1];
        n = 1u, contig = 0u;
      } else if (form == 1u) {  // buffer: step 4 or a stride; words k loaded iff 4k + 4 <= room; the others read 0
        static const uint steps[7] = {4, 4, 8, 12, 16, 48, 256};
        uint step = steps[rnd() % 7u], room = rnd() % 21u;
        uint32_t a = at & ~3u;
        for (uint k = 0; k < n; k++) if (4u * k + 4u <= room) { r[k] = pz_word(a + k * step); t |= g_pzin[a + k * step]; }
      } else {  // global / scalar: n contiguous words at the 4-aligned address (the loaders floor it)
        uint32_t a = at & ~3u;
        for (uint k = 0; k < n; k++) { r[k] = pz_word(a + 4u * k); t |= g_pzin[a + 4u * k]; }
      }
      sl[j].kind = kind, sl[j].n = n, sl[j].contig = contig, sl[j].truth = t, sl[j].fa = at, sl[j].fs = fs, sl[j].fr = fr, sl[j].ff = ff;
      memcpy(sl[j].r, r, sizeof r);
      uint x = kind == 2u ? pz_frule(neg, at, n, fs, ff, fr) : pz_rule(neg, kind, n, contig, r);
      h = neg == 3 ? x : (h | x);  // rxh_ = rxh_ | xn_rt_pslot(...)
      sites++, truth += t != 0u, fp += x && !t;
    }
    clusters++, fired += h != 0u;
    for (unsigned j = 0; j < ns; j++) {  // g_rx_pc: each slot whose own rule hits runs the full check
      uint own = !h ? 0u : sl[j].kind == 2u ? pz_frule(neg, sl[j].fa, sl[j].n, sl[j].fs, sl[j].ff, sl[j].fr) : pz_rule(neg, sl[j].kind, sl[j].n, sl[j].contig, sl[j].r);
      if (sl[j].truth && !own) missed++;
    }
  }
  static const char *const nn[8] = {"", " (neg: last word only)", " (neg: 16-bit skipped)", " (neg: cluster OR dropped)", " (neg: formatted strided first/last only)",
                                    " (neg: formatted contiguous last word not the last byte's)", " (neg: 8-bit at the wrong parity)",
                                    " (neg: wide scalar last word only)"};
  printf("poison%s: %u clusters (%u fired), %u sites, %u read poisoned bytes, missed %u, false positives %u\n", nn[neg], clusters, fired, sites, truth, missed, fp);
  if (!neg && missed) FAIL("poison: %u sites read poisoned bytes and did not reach the full check", missed);
  if (neg && !missed) FAIL("poison neg %d: no site missed (fault not caught)", neg);
}
static XnRtTwin ent(uint32_t id, uint64_t va, uint64_t bytes) { XnRtTwin t; memset(&t, 0, sizeof t); t.id = id, t.va = va, t.end = va + bytes; return t; }
static void api(void) {
  void *mem = calloc(1, (size_t)XN_RT_BUF_BYTES);
  XnRtState s;
  xnRtStateInit(&s, mem);
  char why[96];
  const uint64_t B0 = 0x8a00000000ull;
  XnRtTwin a[3] = {ent(1, B0 + 0x100, 0x2f00), ent(2, B0 + 0x3000, 0x100), ent(3, B0 + 0x3100, 0x1000 + 0x40)};  // 2, 3 share page 3
  if (!xnRtApply(&s, a, 3, NULL, 0, 0, why)) FAIL("apply: %s", why);
  if (g_neg) {  // planted: the last page of entry 3 missing (BitmapMissingPage)
    uint32_t p = (uint32_t)((a[2].end - 1 - XN_RT_BASE_VA) >> 12);
    ((uint32_t *)mem)[XN_RT_L1_AT + (p >> 5)] &= ~(1u << (p & 31));
  }
  for (int k = 0; k < 3; k++) {
    uint64_t lo = a[k].va & ~0xfffull, hi = (a[k].end + 0xfff) & ~0xfffull;
    uint32_t set = xnRtPagesSet(&s, a[k].va, a[k].end);
    if (set != (uint32_t)((hi - lo) >> 12)) FAIL("entry %u: %u of %llu pages set", a[k].id, set, (unsigned long long)((hi - lo) >> 12));
  }
  XnRtTwin overlap = ent(4, B0 + 0x2000, 0x2000);
  if (xnRtApply(&s, &overlap, 1, NULL, 0, 0, why)) FAIL("overlapping entry accepted");
  uint32_t drop = 3;
  if (!g_neg && !xnRtApply(&s, NULL, 0, &drop, 1, 0, why)) FAIL("clear: %s", why);
  if (g_neg) {}  // planted: the clear is skipped (BitmapClearedEarly's dual: ReadThroughOutlivesExclude)
  // R4 guard: entry 3's pages may be lifted only once no bit is left on them, except page 3 which entry 2 still holds
  uint32_t left = xnRtPagesSet(&s, B0 + 0x4000, a[2].end);
  if (left) FAIL("after ClearReadThrough of 3, %u of its own pages still set (Unexclude must wait)", left);
  if (!xnRtPagesSet(&s, B0 + 0x3000, B0 + 0x3001)) FAIL("shared page 3 cleared while entry 2 holds it");
  if (s.live != (g_neg ? 3u : 2u) || !xnRtSlotOf(&s, 1) || !xnRtSlotOf(&s, 2)) FAIL("the published version has %u entries", s.live);
  // Look up the published root as the GPU does.
  const uint32_t root = xnRtRoot(&s);
  const int f2 = xnRtFind(&s, root, B0 + 0x3050);
  if (f2 < 0 || xnRtSlotEntry(&s, (uint32_t)f2)->id != 2 || xnRtFind(&s, root, B0 + 0x50) != -1 || xnRtFind(&s, root, B0 + 0x3100) != -1) FAIL("xn_rt_find3");
  xnRtStateFree(&s);
  free(mem);
}

static void volume_slices(void) {
  // 33-cube, 8-byte elements, 4 KiB blocks with eight interleaved Z slices.
  TexJob a = {.kernel = 3, .to_title = 1, .bytes = 102400, .param = {0xcc6c12, 5, 0, 0, 0, 9, 0, 0x210021}};
  TexJob b = a;
  for (a.slice = 0; a.slice < 8; ++a.slice)
    for (b.slice = 0; b.slice < 16; ++b.slice)
      if (texSeparateVolumeSlices(&a, &b) != (a.slice != (b.slice & 7))) FAIL("Z swizzle alias");
  a.slice = 0; b.slice = 1;
  b.param[3] = 8;
  if (texSeparateVolumeSlices(&a, &b)) FAIL("different bases");
  b.param[3] = 0; b.src_kind = GPU_CONV_SRC_LANE_IMAGE;
  if (texSeparateVolumeSlices(&a, &b)) FAIL("snapshot job");
  a.param[0] = b.param[0] = 255; b.src_kind = 0;
  if (texSeparateVolumeSlices(&a, &b)) FAIL("linear job");
}

int main(int argc, char **argv) {
  volume_slices();
  const char *list = "tests/fixtures/mc2/rt/v5_writable_layouts.txt";
  for (int i = 1; i < argc; i++) {
    if (!strcmp(argv[i], "--neg")) g_neg = 1;
    else if (!strcmp(argv[i], "--layouts") && i + 1 < argc) list = argv[++i];
    else { fprintf(stderr, "usage: %s [--neg] [--layouts FILE]\n", argv[0]); return 2; }
  }
  if (g_neg) {  // each planted fault alone must fail
    unsigned caught = 0, n = 0;
    int f0;
    f0 = g_fail; atomicity(); n++; caught += g_fail == f0;  // neg mode: atomicity FAILs only if the model is too weak
    f0 = g_fail; vote(); n++; caught += g_fail == f0;
    f0 = g_fail; api(); n++; caught += g_fail > f0;          // the planted API faults must FAIL
    f0 = g_fail; desc_check(1); n++; caught += g_fail == f0;  // (v-c) negs: these FAIL only if the planted fault went unseen
    f0 = g_fail; desc_check(2); n++; caught += g_fail == f0;
    for (int k = 1; k <= 7; k++) { f0 = g_fail; poison_check(k); n++; caught += g_fail == f0; }  // POISON-COMPARE negs
    // the decode with a wrong inverse row must fail the round trip
    {
      TexDesc d = {.format = 54, .dimension = 2, .width = 640, .height = 360, .depth = 1, .levels = 1, .slices = 1, .samples = 1, .mode = 2};
      XnRtPlane p; char why[96]; XnRtTwin t; TexLayout l; uint c[5];
      n++;
      if (!texRtPlane(&d, 0, &p, why) && xnRtBuildEntry(&p, XN_RT_F_BITS, &t, why) && !texLayout(&d, &l, why)) {
        t.end = l.bytes;
        XnRtTwin u = t;
        u.inv[p.e] ^= 1u;  // one bit of the inverse wrong
        unsigned diff = 0;
        for (uint64_t o = 0; o < l.bytes; o++) {
          uint c2[5];
          uint a1 = xn_rt_decode(&t, o, c), a2 = xn_rt_decode(&u, o, c2);
          diff += a1 != a2 || (a1 && memcmp(c, c2, sizeof c));
        }
        caught += diff != 0;
        printf("  neg wrong inverse: %u offsets decode differently\n", diff);
      }
    }
    if (caught == n) { printf("rt_decode --neg: ALL %u/%u planted faults caught\n", caught, n); return 1; }
    printf("rt_decode --neg: only %u/%u caught\n", caught, n);
    return 0;
  }
  // 1. round trips
  Stats st = {0};
  FILE *f = fopen(list, "r");
  if (!f) { fprintf(stderr, "cannot open %s\n", list); return 2; }
  char line[512];
  unsigned shown = 0;
  while (fgets(line, sizeof line, f)) {
    unsigned fm, mo, dim, w, h, dp, lv, sl, pl, nm, cnt;
    unsigned long long by;
    if (line[0] == '#' || sscanf(line, "%u %u %u %u %u %u %u %u %u %u %u %llu", &fm, &mo, &dim, &w, &h, &dp, &lv, &sl, &pl, &nm, &cnt, &by) != 12) continue;
    TexDesc d = {.format = fm, .dimension = dim, .width = w, .height = h, .depth = dp, .levels = lv, .slices = sl, .samples = 1, .mode = mo};
    char why[96] = "";
    int r = round_trip(&d, 1, why);
    st.layouts++, st.twins += cnt, st.all_bytes += by;
    if (r < 0) FAIL("layout fmt %u mode %u dim %u %ux%ux%u L%u S%u: %s", fm, mo, dim, w, h, dp, lv, sl, why);
    if (r > 0) { st.eligible++, st.eligible_twins += cnt, st.eligible_bytes += by; }
    else if (r == 0 && shown++ < 400) printf("  ineligible: fmt %u mode %u dim %u %ux%ux%u L%u S%u planes %u (x%u, %llu B): %s\n", fm, mo, dim, w, h, dp, lv, sl, pl, cnt, by, why);
  }
  fclose(f);
  printf("v5 writable layouts: %llu distinct, %llu eligible and bit-exact vs texTile; twins %llu/%llu eligible (%.1f%%), bytes %.1f%%\n",
         (unsigned long long)st.layouts, (unsigned long long)st.eligible, (unsigned long long)st.eligible_twins, (unsigned long long)st.twins,
         st.twins ? 100.0 * (double)st.eligible_twins / (double)st.twins : 0.0, st.all_bytes ? 100.0 * (double)st.eligible_bytes / (double)st.all_bytes : 0.0);
  // synthetic sweep: every mode with an equation x element size x 2D / array / 3D, odd sizes, mips
  static const uint32_t fmt_by_e[5] = {62, 57, 42, 17, 3};  // R8_UINT, R16_UINT, R32_UINT, R32G32_UINT, R32G32B32A32_UINT
  unsigned sw = 0, swe = 0;
  for (uint32_t mode = 0; mode < 32; mode++)
    for (uint32_t e = 0; e < 5; e++)
      for (uint32_t shape = 0; shape < 4; shape++) {
        TexDesc d = {.format = fmt_by_e[e], .dimension = shape == 3 ? 3 : 2, .width = 37 + 64 * shape, .height = 29 + 16 * shape, .depth = shape == 3 ? 9 : 1,
                     .levels = shape == 1 ? 3 : 1, .slices = shape == 2 ? 5 : 1, .samples = 1, .mode = mode};
        char why[96] = "";
        int r = round_trip(&d, 4, why);
        sw++;
        if (r < 0) FAIL("sweep mode %u e %u shape %u: %s", mode, e, shape, why);
        swe += r > 0;
      }
  printf("synthetic sweep: %u layouts, %u eligible and bit-exact\n", sw, swe);
  atomicity();
  vote();
  api();
  desc_check(0);
  pz_bytes();
  poison_check(0);
  printf("rt_decode: %s (%d failures)\n", g_fail ? "FAIL" : "PASS", g_fail);
  return g_fail ? 1 : 0;
}
