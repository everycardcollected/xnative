// The shader of include/xn_tm_direct.h, and its counters.
#include "xn_tm_direct.h"
#include <stdatomic.h>
#include <stdio.h>

// The guest side is tex_convert_batch of tex_layout.c, with its equations and helpers; the other side is Map::at of direct.rs.
// A block outside of the texture's place is not written at all. Blocks whose guest bytes lie outside of the job keep what they have.
static const char source[] =
"\nstruct DirectItem { Job j; device uchar *title; device uchar *heap; uint at, lo, hi, pitch, tile, tg_end, tg_w, quad; };\n"
"static_assert(sizeof(DirectItem) == 112, \"DirectItem size\");\n"
"static inline uint tm_spread(uint v) { v = (v | (v << 4)) & 0x0f0fu; v = (v | (v << 2)) & 0x3333u; return (v | (v << 1)) & 0x5555u; }\n"
"static inline uint tm_direct_at(constant DirectItem &it, uint x, uint y, uint e) {\n"
"  const uint tw = it.tile & 255u, th = it.tile >> 8, n = min(tw, th), low = (1u << n) - 1u;\n"
"  const uint ix = x & ((1u << tw) - 1u), iy = y & ((1u << th) - 1u);\n"
"  const uint in = tm_spread(ix & low) | (tm_spread(iy & low) << 1) | (((ix >> n) | (iy >> n)) << (2u * n));\n"
"  return it.at + (((((y >> th) * it.pitch + (x >> tw)) << (tw + th)) + in) << e);\n"
"}\n"
"static inline void tm_direct_put(constant DirectItem &it, uint gx, uint gy, ulong at, uint e) {\n"
"  if (at >= it.j.bytes) return;\n"                       // also what lies before the range: it wraps
"  const uint d = tm_direct_at(it, (it.j.p[6] & 65535u) + gx, (it.j.p[6] >> 16) + gy, e);\n"
"  if (d < it.lo || d >= it.hi || it.hi - d < (1u << e)) return;\n"
"  device uchar *from = it.title + at, *to = it.heap + d;\n"
"  if (e == 4u) *(device uint4 *)to = *(device uint4 *)from;\n"
"  else if (e == 3u) *(device uint2 *)to = *(device uint2 *)from;\n"
"  else if (e == 2u) *(device uint *)to = *(device uint *)from;\n"
"}\n"
"kernel void tm_direct(constant uint4 &hdr [[buffer(0)]], constant DirectItem *items [[buffer(1)]], uint2 tg [[threadgroup_position_in_grid]], uint2 tid [[thread_position_in_threadgroup]]) {\n"
"  const uint g = tg.y * hdr.y + tg.x;\n"
"  if (tg.x >= hdr.y || g >= hdr.z) return;\n"
"  uint lo = 0u, hi = hdr.x;\n"
"  for (uint turn = 0u; turn < 16u && lo < hi; ++turn) { const uint mid = (lo + hi) >> 1; if (items[mid].tg_end <= g) lo = mid + 1u; else hi = mid; }\n"
"  if (lo < hi || lo >= hdr.x) return;\n"
"  constant DirectItem &it = items[lo];\n"
"  const uint mine = g - (lo ? items[lo - 1u].tg_end : 0u), row = mine / it.tg_w, side = 3u + it.quad;\n"
"  const uint gx = ((mine - row * it.tg_w) << side) + tid.x, gy = (row << side) + tid.y;\n"
"  const uint w = it.j.p[7] & 65535u, h = it.j.p[7] >> 16, p0 = it.j.p[0], e = it.j.kernel_;\n"
"  const uint eq = p0 & 255u, log2 = (p0 >> 8) & 31u, bw = (p0 >> 13) & 31u, bh = (p0 >> 18) & 15u;\n"
"  const uint x = gx + (it.j.p[6] & 65535u) + (it.j.p[2] & 65535u), y = gy + (it.j.p[6] >> 16) + (it.j.p[2] >> 16);\n"
"  if (gx >= w || gy >= h) return;\n"
"  const ulong tile = ((ulong(it.j.p[4]) << 32) | it.j.p[3]) + (((ulong(y >> bh) * it.j.p[1]) + (x >> bw)) << log2);\n"
"  if (eq == 255u) { tm_direct_put(it, gx, gy, tile + ((x & ((1u << bw) - 1u)) << e), e); return; }\n"
"  constant Eq &q = equations[eq];\n"
"  const uint first = swiz_z(q, uint(it.j.slice)) ^ swiz_xy(q, x, y, log2);\n"
"  if (!it.quad) { tm_direct_put(it, gx, gy, tile + first, e); return; }\n"
// A group of 16x16 blocks: the four differ only in bit three of x and y (execUploadQuad).
"  #pragma unroll\n"
"  for (uint k = 0u; k < 4u; ++k) {\n"
"    const uint dx = (k & 1u) << 3, dy = (k & 2u) << 2;\n"
"    tm_direct_put(it, gx + dx, gy + dy, tile + (first ^ (dx ? q.ax[3] : 0u) ^ (dy ? q.ay[3] : 0u)), e);\n"
"  }\n"
"}\n";
const char *xnTmDirectSource(void) { return source; }

static _Atomic int state;
static _Atomic uint32_t check_us;
// refused shapes
enum { SEATS = 512, SHOWN = 16 };
static _Atomic uint64_t shape_of[SEATS], shape_jobs[SEATS + 1];   // the last: no seat was left
static uint64_t least(uint64_t v, uint64_t most) { return v < most ? v : most; }
uint64_t xnTmDirectShapeId(uint32_t why, uint32_t format, uint32_t usage, uint32_t w, uint32_t h, uint32_t mips, uint32_t slices) {
  return (uint64_t)(why & 15) | least(format, 1023) << 4 | (uint64_t)(usage & 31) << 14 | least(w, 16383) << 19 | least(h, 16383) << 33 | least(mips, 15) << 47 | least(slices, 8191) << 51;
}
void xnTmDirectShapeCount(uint64_t shape) {
  uint32_t i = (uint32_t)(shape * 0x9E3779B97F4A7C15ull >> 55);   // 9 bits
  for (uint32_t k = 0; k < SEATS; k++, i = (i + 1) % SEATS) {
    uint64_t is = atomic_load_explicit(&shape_of[i], memory_order_relaxed);
    if (is == shape || (!is && (atomic_compare_exchange_strong(&shape_of[i], &is, shape) || is == shape))) { atomic_fetch_add_explicit(&shape_jobs[i], 1, memory_order_relaxed); return; }
  }
  atomic_fetch_add_explicit(&shape_jobs[SEATS], 1, memory_order_relaxed);
}
size_t xnTmDirectShapeLine(char *out, size_t cap) {
  uint64_t jobs[SEATS];
  uint32_t shapes = 0;
  for (int i = 0; i < SEATS; i++) jobs[i] = atomic_load(&shape_jobs[i]), shapes += jobs[i] != 0;
  if (!shapes) return 0;
  size_t n = (size_t)snprintf(out, cap, "[TM_DIRECT_NO] shapes=%u no_seat=%llu why/format/usage/size/mips/slices=jobs:", shapes, (unsigned long long)atomic_load(&shape_jobs[SEATS]));
  for (int k = 0; k < SHOWN && n < cap; k++) {
    int top = 0;
    for (int i = 1; i < SEATS; i++) if (jobs[i] > jobs[top]) top = i;
    if (!jobs[top]) break;
    const uint64_t s = atomic_load(&shape_of[top]);
    n += (size_t)snprintf(out + n, cap - n, " %u/%u/%u/%ux%u/%u/%u=%llu", (unsigned)(s & 15), (unsigned)(s >> 4 & 1023), (unsigned)(s >> 14 & 31), (unsigned)(s >> 19 & 16383), (unsigned)(s >> 33 & 16383),
                          (unsigned)(s >> 47 & 15), (unsigned)(s >> 51), (unsigned long long)jobs[top]);
    jobs[top] = 0;
  }
  return n < cap ? n : cap - 1;
}

static _Atomic uint64_t jobs_of[XN_TMD_REASONS], bytes_of[XN_TMD_REASONS];
int g_xn_tm_direct_on = -1;
uint32_t g_xn_tm_direct_ask = 1;
int xnTmDirectState(void) { return atomic_load_explicit(&state, memory_order_acquire); }
void xnTmDirectSetState(int s, double ms) { atomic_store(&check_us, (uint32_t)(ms * 1e3)); atomic_store_explicit(&state, s, memory_order_release); }
void xnTmDirectCount(uint32_t why, uint32_t jobs, uint64_t bytes) {
  if (why >= XN_TMD_REASONS) return;
  atomic_fetch_add_explicit(&jobs_of[why], jobs, memory_order_relaxed);
  atomic_fetch_add_explicit(&bytes_of[why], bytes, memory_order_relaxed);
}
size_t xnTmDirectLine(char *out, size_t cap) {
  static const char *const name[XN_TMD_REASONS] = {"", "kind", "block", "lossless", "size", "uneven", "metal_size", "to_guest", "source", "volume", "plane", "job", "place",
    "no_place", "tiled", "checking", "off"};
  static const char *const is[] = {"checking", "on", "OFF"};
  uint64_t jobs = 0, bytes = 0;
  for (int i = 1; i < XN_TMD_REASONS; i++) jobs += atomic_load(&jobs_of[i]), bytes += atomic_load(&bytes_of[i]);
  size_t n = (size_t)snprintf(out, cap, "[TM_DIRECT] state=%s check_ms=%.2f direct=%llu/%.1fMiB copied=%llu/%.1fMiB", is[xnTmDirectState() % 3], atomic_load(&check_us) / 1e3,
                              (unsigned long long)atomic_load(&jobs_of[0]), (double)atomic_load(&bytes_of[0]) / 1048576, (unsigned long long)jobs, (double)bytes / 1048576);
  for (int i = 1; i < XN_TMD_REASONS; i++) {
    const uint64_t j = atomic_load(&jobs_of[i]);
    if (j && n < cap) n += (size_t)snprintf(out + n, cap - n, " %s=%llu", name[i], (unsigned long long)j);
  }
  return n < cap ? n : cap - 1;
}
