// Compile with MTLMathModeSafe. A tile covers 64 consecutive triangles.
// Expansion removes index-buffer identity from the Metal refit contract.
// Never publish a result unless the per-build error word is still zero.
static const char exec_rt_direct[] = R"(
#include <metal_stdlib>
using namespace metal;
struct RtDirectJob {
  ulong vertices, indices, transform, output, errors;
  uint index_bytes, vertex_count, triangles, stride, vertex_format, index_format;
};
static_assert(sizeof(RtDirectJob) == 64, "rt_decode_direct ABI");
#ifdef RT_WOKE   // RT_OFF, see rt_decode_triangle. For each job: its part of the number list, the upper bits of its numbers, and which bin it writes to (one geometry of one tree)
struct RtOffJob { ulong map; uint first, bin; ulong marks, pad; };
struct RtOffBin { atomic_uint empty, again; uint room, cap; ulong lists, slot, sums; atomic_uint places; uint whole; };   // empty triangles that are in the tree, triangles alive without a place in it; how many empty ones a new tree keeps; lists: cap x revived, cap x free places; places: how many of the reserve are free
#define RT_OFF_ARG , const device RtOffJob *offJobs, device RtOffBin *offBins
#define RT_OFF_BUF const device RtOffJob *offJobs [[buffer(2)]], device RtOffBin *offBins [[buffer(3)]],
#define RT_OFF_USE , offJobs, offBins
#else
#define RT_OFF_ARG
#define RT_OFF_BUF
#define RT_OFF_USE
#endif

inline bool rt_indices(const device RtDirectJob &g, uint i, thread uint3 &ix) {
  const device uint *d = (const device uint *)g.indices;
  if (g.index_format == 53) {
    uint blocks = d[0] & 0x1ffffu, words = d[1];
    uint first = 3u + 4u * blocks;
    if (i >= words || first > g.index_bytes / 4u || words > g.index_bytes / 4u - first) return false;
    uint tri = d[first + i], block = tri >> 21;
    if (block >= blocks) return false;
    const device uint *rec = d + 3 + 4 * block;
    uint base = ((rec[0] & 0x4000u) << 2) | (rec[1] & 65535u);
    uint3 at = base + (uint3(tri, tri >> 7, tri >> 14) & 127u);
    uint stream = (first + words) * 4;
    if (any(at >= (g.index_bytes - stream) / 2)) return false;
    const device ushort *p = (const device ushort *)(g.indices + stream);
    ix = uint3(p[at.x], p[at.y], p[at.z]);
    if (g.stride & 0x8000u) ix = ix.zyx;
  } else if (g.index_format == 57) {
    const device ushort *p = (const device ushort *)g.indices + 3u * i;
    ix = uint3(p[0], p[1], p[2]);
  } else {
    ix = uint3(d[3u*i], d[3u*i+1], d[3u*i+2]);
  }
  return all(ix < g.vertex_count);
}

inline float3 rt_raw_position(const device RtDirectJob &g, uint i, bool rehydrate) {
  // The ordinary VF16 builder rounds the scale product before adding
  // the bias. Rehydrate uses fused operations. Its transform adds the
  // zero translation last, which matters for the sign of zero.
  #pragma clang fp contract(off)
  ulong pos = g.vertices + ulong(i) * (g.stride & 0x7fffu);
  float3 p;
  if (g.vertex_format == 16) {
    const device uint *h = (const device uint *)g.vertices;
    const device uint *v = (const device uint *)(pos + 32);
    uint3 q = uint3(v[0] >> 8, ((v[1] & 65535u) << 8) | (v[0] & 255u), v[1] >> 16);
    float3 bias = as_type<float3>(uint3(h[0], h[1], h[2]));
    float3 scale = as_type<float3>(uint3(h[4], h[5], h[6]));
    p = rehydrate ? fma(float3(q), scale, bias) : float3(q) * scale + bias;
    if (h[3] == 0) p = p.zyx;
    else if (h[3] == 1) p = p.yzx;
  } else {
    p = float3(*(const device packed_float3 *)pos);
  }
  return p;
}

inline float3 rt_apply_transform(const device RtDirectJob &g, float3 p, bool rehydrate) {
  #pragma clang fp contract(off)
  if (g.transform) {
    const device float *m = (const device float *)g.transform;
    float3 r;
    for (uint j = 0; j < 3; ++j, m += 4)
      r[j] = rehydrate ? fma(m[2], p.z, fma(m[1], p.y, m[0] * p.x)) + m[3]
                       : ((m[0] * p.x + m[1] * p.y) + m[2] * p.z) + m[3];
    return r;
  }
  return p;
}

inline bool rt_is_nan(float x) {
  return (as_type<uint>(x) & 0x7fffffffu) > 0x7f800000u;
}

inline bool rt_position_valid(float3 p) {
  return all((as_type<uint3>(p) & 0x7fffffffu) <= as_type<uint>(1e10f));
}

inline bool rt_position_valid_or_nan(float3 p) {
  uint3 b = as_type<uint3>(p) & 0x7fffffffu;
  return all(b <= as_type<uint>(1e10f) || b > 0x7f800000u);
}

inline uint rt_corners(const device RtDirectJob &g, uint i, bool rehydrate, thread float3 &a, thread float3 &b, thread float3 &c) {
  uint3 ix;
  uint error = 1;
  a = b = c = 0;
  if (rehydrate) {
    // Only the observed VF16 / packed input with a linear transform.
    // A translation needs its own rounding proof. Reject the entire BLAS.
    if (g.vertex_format != 16 || g.index_format != 53) error = 4;
    else if (g.transform) {
      const device float *m = (const device float *)g.transform;
      if (m[3] != 0 || m[7] != 0 || m[11] != 0) error = 4;
    }
  }
  if (error != 4 && rt_indices(g, i, ix)) {
    a = rt_raw_position(g, ix.x, rehydrate);
    b = rt_raw_position(g, ix.y, rehydrate);
    c = rt_raw_position(g, ix.z, rehydrate);
    // D3D12 Raytracing spec: a triangle with NaN in any vertex's X coordinate
    // is a valid inactive triangle (e.g. disabled/damaged vehicle sub-parts).
    // Emit a degenerate (0,0,0) triangle with error = 0 unless another coordinate
    // is Inf or non-NaN out-of-range (> 1e10).
    if (rt_is_nan(a.x) || rt_is_nan(b.x) || rt_is_nan(c.x)) {
      error = rt_position_valid_or_nan(a) && rt_position_valid_or_nan(b) &&
              rt_position_valid_or_nan(c) ? 0u : 2u;
      a = b = c = float3(0);
    } else {
      a = rt_apply_transform(g, a, rehydrate);
      b = rt_apply_transform(g, b, rehydrate);
      c = rt_apply_transform(g, c, rehydrate);
      error = rt_position_valid(a) && rt_position_valid(b) && rt_position_valid(c) ? 0u : 2u;
    }
  }
  if (error) a = b = c = float3(0);
  return error;
}

inline void rt_decode_triangle(const device RtDirectJob *jobs, const device uint2 *tiles,
                               uint tid, bool rehydrate RT_OFF_ARG) {
  uint2 tile = tiles[tid >> 6];
  const device RtDirectJob &g = jobs[tile.x];
  uint i = tile.y + (tid & 63u);
  if (i >= g.triangles) return;
  float3 a, b, c;
  const uint error = rt_corners(g, i, rehydrate, a, b, c);
  if (error) atomic_fetch_or_explicit((device atomic_uint *)g.errors, error, memory_order_relaxed);
  device packed_float3 *dst = (device packed_float3 *)g.output + 3u * i;
  // RT_OFF. A part of a mesh that is not shown is collapsed by the title's skinning: all three corners at 0 (or, by DXR's own rule, NaN in x). Stride bit 16: a new tree gets only the first of them as points, `room` for each bin;
  // the others go in as NaN, which Metal's builder leaves out. Bit 17, an update in place: a triangle the tree was built without (its mark is 2) keeps NaN in its own place for good. When it lives again, rt_off_lend writes it into the place of a
  // reserve triangle that is empty in this very update, with its own number, before the tree is updated. Only the reserve lends, which its mark says: Metal stores two triangles with a common edge at the build as one, and an update that
  // moves one of them away loses it (pairtest, 25 December 2026). Points at 0 have no such partner. Every update writes all places and numbers again, so nothing about who borrowed what outlives it.
#ifdef RT_WOKE
  if (g.stride & 0x10000u) {
    const device RtOffJob &off = offJobs[tile.x]; device RtOffBin &bin = offBins[off.bin]; device uint2 *list = (device uint2 *)bin.lists;
    const uint mark = ((const device uchar *)off.marks)[i];   // of the last build: 0 in the tree, 1 empty reserve, 2 left out, 3 empty and in the tree beyond the reserve (bin.whole: a tree with all of them). Asking the old corners instead cost 0.3 ms for 1.8 million triangles
    const bool empty = !error && all(a == 0) && all(b == 0) && all(c == 0), update = (g.stride & 0x20000u) != 0u, without = update && mark == 2u;
    bool out = without;
    if (without && !empty && !error) { const uint n = atomic_fetch_add_explicit(&bin.again, 1u, memory_order_relaxed); if (n < bin.cap) list[n] = uint2(tile.x, i); }
    if (update && bin.whole && mark && !empty && !error) atomic_fetch_add_explicit(&bin.again, 1u, memory_order_relaxed);   // it has a place of its own; counted to see how steady the object is
    uint kind = out ? 2u : 0u;
    if (empty && !without) {
      const uint n = atomic_fetch_add_explicit(&bin.empty, 1u, memory_order_relaxed);
      if (!update) { out = n >= bin.room && !bin.whole; kind = out ? 2u : n < bin.room ? 1u : 3u; }
      else if (mark == 1u && !bin.whole) { const uint m = atomic_fetch_add_explicit(&bin.places, 1u, memory_order_relaxed); if (m < bin.cap) list[bin.cap + m] = uint2(tile.x, i); }
    }
    if (!update) ((device uchar *)off.marks)[i] = uchar(kind);
    const bool kept = without && !empty && !error;   // alive, left out: its corners stay here for rt_off_heal, with NaN in the first x, which goes to the number list (nothing can hit this triangle, so nobody asks for its number)
    ((device uint *)off.map)[i] = kept ? as_type<uint>(a.x) : off.first | i;
    if (kept) a.x = as_type<float>(0x7fc00000u);
    else if (out) a = b = c = as_type<float3>(uint3(0x7fc00000u));
  }
#endif
  dst[0] = packed_float3(a);
  dst[1] = packed_float3(b);
  dst[2] = packed_float3(c);
}

kernel void rt_decode_direct(const device RtDirectJob *jobs [[buffer(0)]],
                             const device uint2 *tiles [[buffer(1)]], RT_OFF_BUF
                             uint tid [[thread_position_in_grid]]) {
  rt_decode_triangle(jobs, tiles, tid, false RT_OFF_USE);
}

#ifdef RT_WOKE
// After the decode, before the update of the trees: the n-th revived triangle gets the n-th free place of its bin. 2,048 lanes for each bin (tiles: 64 lanes of a bin). Lane 0 reports to the processor: slot words: revived ones without a place, empty ones in the tree, revived ones;
// sums: revived, without a place, most revived in one bin, fewest free places left over.
kernel void rt_off_lend(const device RtDirectJob *jobs [[buffer(0)]], const device uint2 *tiles [[buffer(1)]], RT_OFF_BUF uint tid [[thread_position_in_grid]]) {
  const uint2 tile = tiles[tid >> 6]; device RtOffBin &bin = offBins[tile.x]; const uint k = tile.y + (tid & 63u), again = atomic_load_explicit(&bin.again, memory_order_relaxed), places = min(atomic_load_explicit(&bin.places, memory_order_relaxed), bin.cap);
  if (!k && bin.slot) {
    device atomic_uint *slot = (device atomic_uint *)bin.slot, *sums = (device atomic_uint *)bin.sums; const uint over = again > places && !bin.whole ? again - places : 0u;
    atomic_fetch_add_explicit(slot + 1, atomic_load_explicit(&bin.empty, memory_order_relaxed), memory_order_relaxed);
    atomic_fetch_add_explicit(slot + 3, 1u, memory_order_relaxed);
    if (again) {
      atomic_fetch_add_explicit(slot + 2, again, memory_order_relaxed);
      if (bin.whole) return;
      atomic_fetch_add_explicit(sums, again, memory_order_relaxed);
      if (over) { atomic_fetch_add_explicit(slot, over, memory_order_relaxed); atomic_fetch_add_explicit(sums + 1, over, memory_order_relaxed); }
      atomic_fetch_max_explicit(sums + 2, again, memory_order_relaxed); atomic_fetch_min_explicit(sums + 3, places - min(places, again), memory_order_relaxed);
    }
  }
  if (k >= min(again, places)) return;
  const device uint2 *list = (const device uint2 *)bin.lists; const uint2 who = list[k], place = list[bin.cap + k];
  float3 a, b, c; rt_corners(jobs[who.x], who.y, false, a, b, c);
  device packed_float3 *dst = (device packed_float3 *)jobs[place.x].output + 3u * place.y;
  dst[0] = packed_float3(a); dst[1] = packed_float3(b); dst[2] = packed_float3(c);
  ((device uint *)offJobs[place.x].map)[place.y] = offJobs[who.x].first | who.y;
}

// The last update of an object left triangles without a place, and no other came: its corners as they should be, from our own copy into new memory, for one build with everything. A triangle that was left out gets its corners back, or a point at 0
// if it is still empty; a reserve triangle whose place was lent (it holds another one's number) is a point again. Everything has its own number.
struct RtHealJob { ulong corners, map, marks, to_corners, to_map; };
struct RtHealTile { uint job, at, n, first; };   // 64 triangles at most: from place `at` on, the first one's number
kernel void rt_off_heal(const device RtHealJob *jobs [[buffer(0)]], const device RtHealTile *tiles [[buffer(1)]], uint tid [[thread_position_in_grid]]) {
  const RtHealTile t = tiles[tid >> 6]; const uint k = tid & 63u, i = t.at + k, own = t.first + k;
  if (k >= t.n) return;
  const RtHealJob j = jobs[t.job];
  const device packed_uint3 *c = (const device packed_uint3 *)j.corners + 3u * i; device packed_uint3 *to = (device packed_uint3 *)j.to_corners + 3u * i;
  uint3 v[3] = {uint3(c[0]), uint3(c[1]), uint3(c[2])};
  const uint mark = ((const device uchar *)j.marks)[i], number = ((const device uint *)j.map)[i];
  if ((mark == 2u && (v[0].y & 0x7fffffffu) > 0x7f800000u) || (mark == 1u && number != own)) v[0] = v[1] = v[2] = uint3(0u);
  else if (mark == 2u) v[0].x = number;
  for (uint q = 0; q < 3u; q++) to[q] = packed_uint3(v[q]);
  ((device uint *)j.to_map)[i] = own;
}
#endif

// Select this kernel only for a verified rehydrate operation. It emits
// object-space triangles, before BVH4 origin adjustment and exponent scaling.
kernel void rt_decode_rehydrate(const device RtDirectJob *jobs [[buffer(0)]],
                                const device uint2 *tiles [[buffer(1)]], RT_OFF_BUF
                                uint tid [[thread_position_in_grid]]) {
  rt_decode_triangle(jobs, tiles, tid, true RT_OFF_USE);
}

// No guest BVH exists in only mode. Emit a geometry/primitive map directly
// from the decoded bins. A failed job stays unindexed and cannot enter a TLAS.
struct RtFinishArgs {
  ulong window, guest, vertices, map, indexed, aux;
  uint count, reuse_map, opaque_count, nonopaque_count;
  ulong jobs, stats;
  uint n, rehydrate;
};
static_assert(sizeof(RtFinishArgs) == 88, "RtExtractBlasArgs ABI");
kernel void rt_finish_direct(constant RtFinishArgs *batch [[buffer(0)]],
                             uint group [[threadgroup_position_in_grid]],
                             uint lane [[thread_position_in_threadgroup]]) {
  const RtFinishArgs a = batch[group];
  uint err = a.jobs ? ((const device uint *)a.aux)[2] : 0u;
  bool valid = a.jobs && !err;
  // A prior bad upload or invalid triangle leaves indexed at zero.
  // Take a uniform snapshot before lane zero publishes the new count.
  threadgroup uint published;
  if (a.reuse_map) {
    if (!lane) published = *(const device uint *)a.indexed;
    threadgroup_barrier(mem_flags::mem_threadgroup);
  }
  if (valid && !(a.reuse_map & 2u) && (!a.reuse_map || published != a.count)) {   // 2: RT_OFF, the decode wrote the numbers
    for (uint j = 0; j < a.n; ++j) {
      const device RtDirectJob &g = ((const device RtDirectJob *)a.jobs)[j];
      device uint *out = (device uint *)a.map + (g.output - a.vertices) / 36;
      for (uint k = lane; k < g.triangles; k += 64)
        out[k] = 0x80000000u | (j << 17) | k;
    }
  } else if (!a.jobs) {
    for (uint k = lane; k < a.count * 3; k += 64)
      ((device packed_float3 *)a.vertices)[k] = packed_float3(0.0f);
  }
  // Ensure all 64 lanes have read a.aux[2] before lane 0 resets err_code for reused BLAS slots.
  threadgroup_barrier(mem_flags::mem_threadgroup);
  if (!lane) {
    if (err) ((device uint *)a.aux)[2] = 0u;
    *(device uint *)a.indexed = valid ? a.count : 0;
    if (a.stats) {
      // RtTrace words: direct, rehydrate, rejected, extracted, then the
      // decode error bits of rejected direct jobs: 1 index, 2 position, 4 unsupported.
      device atomic_uint *st = (device atomic_uint *)a.stats;
      atomic_fetch_add_explicit(st + (valid ? a.rehydrate : 2u), 1u, memory_order_relaxed);
      for (uint k = 0; k < 3; ++k)
        if (err & (1u << k)) atomic_fetch_add_explicit(st + 4 + k, 1u, memory_order_relaxed);
    }
  }
}
)";
