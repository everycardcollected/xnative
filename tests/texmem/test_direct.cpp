// CPU test of the shader tm_direct (src/tex/xn_tm_direct.c): its real text, compiled as C++, writes a texture's jobs into a made-up heap.
//   whole   after the jobs of the whole texture every block lies where xnTmDirectAt says, with the bytes texUntile finds; nothing else in
//           the heap has changed, neither around the texture nor in its padding;
//   parts   the jobs of single 16 KiB ranges write the blocks with bytes in them, and leave the others;
//   clamp   with a wrong start or a smaller place nothing is written outside of the place.
// Faults are planted in the items; each has to be found. xnTmDirectAt itself is compared with the GPU's records by tests/texmem/direct.rs.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <vector>
#include "tex.h"
extern "C" {
#include "xn_tm_tex.h"
}
#include "xn_tm_direct.h"

namespace msl {
typedef unsigned int uint; typedef unsigned short ushort; typedef unsigned char uchar; typedef uint64_t ulong;
struct uint2 { uint x, y; };
struct alignas(16) uint4 { uint x, y, z, w; };
using std::min;
#define kernel static
#define constant const
#define device
#include "tm_direct.inc"
#undef kernel
#undef constant
#undef device
}

static uint64_t fails, found, blocks, ndjobs, nquad, nlinear, npart, nslice, nbatch;
static int quiet, first;   // first: end at the first failure (direct_mutants.py)
#define FAIL(...) do { if (quiet) found++; else if (fails++ < 12) { printf("FAIL: " __VA_ARGS__); printf("\n"); if (first) exit(1); } } while (0)
static uint64_t seed = 0x243f6a8885a308d3ull;
static uint32_t rnd(uint32_t n) { seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17; return (uint32_t)((seed >> 20) % n); }
static uint32_t lg(uint32_t v) { uint32_t r = 0; while ((1u << r) < v) r++; return r; }
static uint32_t mip(uint32_t v, uint32_t k) { return v >> k ? v >> k : 1; }

// What Metal would answer: another way to write the rule, with the first explanation of uneven levels and slices on 16 KiB.
static uint64_t metal_size(uint32_t b, uint32_t px, const TexDesc *d, uint32_t slices) {
  uint64_t at = 0;
  const uint32_t fx = b == 4 ? 64 : b == 8 ? 64 : 32, fy = b == 4 ? 64 : 32;
  uint32_t nx = 0, ny = 0;
  const uint32_t room = d->levels == 1 ? 1 : lg(std::max(d->width, d->height) + 1);   // Metal leaves room for the whole chain
  for (uint32_t k = 0; k < room; k++) {
    const uint32_t w = (mip(d->width, k) + px - 1) / px, h = (mip(d->height, k) + px - 1) / px;
    const uint32_t pw = 1u << lg(w), ph = 1u << lg(h), tx = std::min(pw, fx), ty = std::min(ph, fy), wide = w >= fx && h >= fy, cx = wide ? (w + tx - 1) / tx : pw / tx, cy = wide ? (h + ty - 1) / ty : ph / ty;
    if (!k) nx = cx, ny = cy;
    uint64_t tiles = (uint64_t)cx * cy;
    if (pw >= fx && ph >= fy && ((nx | ny) & ((1u << k) - 1))) tiles += (cx / 2) * (cy / 2);
    at += (tiles * tx * ty * b + 127) & ~127ull;
  }
  return (slices > 1 ? (at + 16383) & ~16383ull : at) * slices;
}

struct Sample {
  TexDesc d; TexLayout l; XnTmTex *t; XnTmDirectMap m; uint32_t b, px;
  uint64_t place;
  std::vector<uint8_t> guest, heap;
  std::vector<std::vector<uint8_t>> want;     // per slice and level, row by row
};
enum { HOLE = 0xEE, VA = 0x40000000 };

static void run(const std::vector<XnTmDirectItem> &items, uint32_t row) {
  const uint32_t groups = items.back().tg_end;
  const msl::uint4 hdr = {(uint32_t)items.size(), row, groups, 0};
  for (uint32_t y = 0; y < (groups + row - 1) / row; y++) for (uint32_t x = 0; x < row; x++)
    for (uint32_t t = 0; t < 64; t++) msl::tm_direct(hdr, (const msl::DirectItem *)items.data(), msl::uint2{x, y}, msl::uint2{t & 7, t >> 3});
}
static std::vector<XnTmDirectItem> items_of(Sample &S, uint64_t lo, uint64_t hi) {
  const XnTmRange r = {1, 7, VA, lo, hi, ~0u, 0};
  std::vector<GpuConvertJob> jobs(xnTmTexJobs(S.t, &r, 0, nullptr, 0));
  xnTmTexJobs(S.t, &r, 0, jobs.data(), (uint32_t)jobs.size());
  std::vector<XnTmDirectItem> out;
  for (const GpuConvertJob &j : jobs) {
    XnTmDirectItem i;
    const uint32_t why = xnTmDirectItem(&S.m, &j, S.place, S.heap.size(), out.empty() ? 0 : out.back().tg_end, &i);
    if (why) { FAIL("a job is refused: %u", why); continue; }
    i.title = (uint64_t)(uintptr_t)S.guest.data() + (j.va - VA);
    i.heap = (uint64_t)(uintptr_t)S.heap.data();
    nquad += i.quad, nlinear += (j.param[0] & 255) == 255, npart += !(j.param[5] & 1), ndjobs++;
    out.push_back(i);
  }
  return out;
}
// Every block: written = the bytes at its guest place lie in [lo, hi).
static void look(Sample &S, uint64_t lo, uint64_t hi, const char *what) {
  std::vector<uint8_t> want(S.heap.size(), HOLE);
  for (uint32_t s = 0; s < S.d.slices; s++) for (uint32_t k = 0; k < S.d.levels; k++) {
    const XnTmDirectLevel &v = S.m.level[k];
    const std::vector<uint8_t> &from = S.want[s * S.d.levels + k];
    for (uint32_t y = 0; y < v.h; y++) for (uint32_t x = 0; x < v.w; x++) {
      const uint64_t g = texTexel(&S.d, &S.l, 0, s * S.d.levels + k, x, y, 0);
      if (g < lo || g >= hi) continue;
      memcpy(&want[S.place + xnTmDirectAt(&S.m, k, s, x, y)], &from[((uint64_t)y * v.w + x) * S.b], S.b);
      blocks++;
    }
  }
  if (want != S.heap) {
    size_t i = 0; while (want[i] == S.heap[i]) i++;
    FAIL("%s: format %u mode %u %ux%u levels %u slices %u, heap byte %zx of place %llx is %02x, not %02x", what, S.d.format, S.d.mode, S.d.width, S.d.height,
         S.d.levels, S.d.slices, i, (unsigned long long)S.place, S.heap[i], want[i]);
  }
}
static void clear(Sample &S) { std::fill(S.heap.begin(), S.heap.end(), (uint8_t)HOLE); }

enum { FAULTS = 7 };
static const char *const fault_name[FAULTS] = {"level start", "tiles in a row", "tile shape", "one item left out", "slice of the guest", "groups of an item", "quad"};
static uint32_t planted[FAULTS], caught[FAULTS];
static int one(const TexDesc *d) {
  Sample S;
  char why[96] = "";
  TexFormat f;
  if (texFormat(d->format, &f, why) != TEX_OK || texLayout(d, &S.l, why) != TEX_OK || S.l.bytes > 12u << 20) return 0;
  S.d = *d; S.b = f.bytes; S.px = f.block_w;
  if (!(S.t = xnTmTexMake(d, why))) return 0;
  const XnTmDirectShape sh = {S.b, S.px, d->width, d->height, d->levels, d->slices, 1, 0, metal_size(S.b, S.px, d, 1)};
  const uint32_t no = xnTmDirectMap(&sh, metal_size(S.b, S.px, d, d->slices), &S.m);
  if (no) { if (no != XN_TMD_UNEVEN) FAIL("map refused %u: %u %ux%u levels %u slices %u", no, d->format, d->width, d->height, d->levels, d->slices); xnTmTexFree(S.t); return 0; }
  S.guest.resize(S.l.bytes);
  for (size_t i = 0; i < S.guest.size(); i++) S.guest[i] = (uint8_t)(rnd(1u << 20) % 0xEE);   // never HOLE
  S.place = 128 * (1 + rnd(300));
  S.heap.resize(S.place + S.m.size + 128 * (1 + rnd(50)));
  for (uint32_t s = 0; s < d->slices; s++) for (uint32_t k = 0; k < d->levels; k++) {
    const XnTmDirectLevel &v = S.m.level[k];
    std::vector<uint8_t> w((size_t)v.w * v.h * S.b);
    if (texUntile(d, &S.l, 0, s * d->levels + k, S.guest.data(), w.data(), (size_t)v.w * S.b) != TEX_OK) FAIL("untile");
    S.want.push_back(w);
  }
  clear(S);
  std::vector<XnTmDirectItem> items = items_of(S, 0, S.l.bytes);
  nslice += d->slices > 1, nbatch += items.size() > 1;
  run(items, 1 + rnd(40));
  look(S, 0, S.l.bytes, "whole");
  for (int i = 0; i < 3; i++) {
    const uint64_t parts = (S.l.bytes + 16383) / 16384, lo = 16384ull * rnd((uint32_t)parts), hi = std::min<uint64_t>(S.l.bytes, lo + 16384ull * (1 + rnd(3)));
    clear(S);
    const std::vector<XnTmDirectItem> some = items_of(S, lo, hi);
    if (!some.empty()) run(some, 1 + rnd(9));
    look(S, lo, hi, "parts");
  }
  // clamp
  clear(S);
  std::vector<XnTmDirectItem> wild = items;
  for (XnTmDirectItem &i : wild) i.at = rnd(~0u), i.pitch = rnd(5000), i.hi -= 16 * rnd((i.hi - i.lo) / 16);
  uint32_t end = 0;
  for (const XnTmDirectItem &i : wild) end = std::max(end, i.hi);
  run(wild, 7);
  for (size_t i = 0; i < S.heap.size(); i++) if ((i < S.place || i >= end) && S.heap[i] != HOLE) { FAIL("clamp: byte %zx written", i); break; }
  // The same with level starts in front of the place, which numbers from the whole range hardly ever give.
  clear(S);
  wild = items;
  for (XnTmDirectItem &i : wild) i.at = 16 * rnd(i.lo / 16);
  run(wild, 7);
  for (size_t i = 0; i < S.place; i++) if (S.heap[i] != HOLE) { FAIL("clamp: byte %zx in front of the place written", i); break; }
  // planted
  quiet = 1;
  for (int k = 0; k < FAULTS; k++) {
    std::vector<XnTmDirectItem> bad = items;
    XnTmDirectItem &i = bad[rnd((uint32_t)bad.size())];
    const uint32_t w = i.job.param[7] & 65535, h = i.job.param[7] >> 16, tw = i.tile & 255, th = i.tile >> 8;
    if (k == 0) i.at += 128;
    if (k == 1) { if (((i.job.param[6] >> 16) + h) <= 1u << th) continue; i.pitch++; }
    if (k == 2) { if (tw == th || w <= 1u << th || h < 2) continue; i.tile = th | tw << 8; }
    if (k == 3) i.tg_w = 1, i.job.param[7] = 0;
    if (k == 4) { if (S.d.slices < 2 || (i.job.param[0] & 255) == 255 || !msl::equations[i.job.param[0] & 255].az[0]) continue; i.job.slice ^= 1; }
    if (k == 5) { if (bad.size() < 2 || &i == &bad.back() || i.tg_w == 0) continue; i.tg_end--; }
    if (k == 6) { if (!i.quad) continue; i.quad = 0; }
    clear(S);
    run(bad, 1 + rnd(9));
    planted[k]++;
    const uint64_t before = found;
    look(S, 0, S.l.bytes, "planted");
    caught[k] += found != before;
  }
  quiet = 0;
  xnTmTexFree(S.t);
  return 1;
}

int main(int argc, char **) {
  first = argc > 1;
  static const uint32_t formats[] = {28, 10, 2, 71, 98, 77, 83};     // 4, 8, 16 bytes; BC1, BC7, BC3, BC5
  static const uint32_t size[][2] = {{1, 1}, {4, 4}, {17, 9}, {64, 64}, {100, 60}, {128, 128}, {257, 129}, {300, 1000}, {513, 40}, {512, 512}, {1024, 300}, {768, 1024}, {20, 900}};
  uint32_t textures = 0, modes = 0;
  for (uint32_t mode = 0; mode < 32; mode++) {
    uint32_t n = 0;
    for (uint32_t f : formats) for (uint32_t go = 0; go < 5; go++) {
      const uint32_t *s = size[rnd(sizeof size / sizeof *size)], most = lg(std::max(s[0], s[1]) + 1);
      TexDesc d = {};
      d.format = f; d.dimension = 2; d.width = s[0]; d.height = s[1]; d.depth = 1; d.samples = 1; d.mode = mode;
      d.slices = go & 1 ? 1 + rnd(5) : 1;
      d.levels = go % 3 == 0 ? 1 : go % 3 == 1 ? most : 1 + rnd(most);
      n += (uint32_t)one(&d);
    }
    textures += n, modes += n > 0;
  }
  printf("%u textures in %u tile modes, %llu jobs (%llu of 16x16 groups, %llu linear, %llu of parts), %llu blocks; %llu with slices, %llu with several jobs\n", textures, modes,
         (unsigned long long)ndjobs, (unsigned long long)nquad, (unsigned long long)nlinear, (unsigned long long)npart, (unsigned long long)blocks, (unsigned long long)nslice, (unsigned long long)nbatch);
  for (int k = 0; k < FAULTS; k++) {
    printf("planted: %-18s %u, found %u\n", fault_name[k], planted[k], caught[k]);
    if (!planted[k] || caught[k] != planted[k]) fails++;
  }
  if (!nquad || !nlinear || !npart || textures < 100) fails++;
  if (fails) printf("FAILED: %llu\n", (unsigned long long)fails); else printf("PASS\n");
  return fails != 0;
}
