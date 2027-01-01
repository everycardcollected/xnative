// The dispatch guard limits each dimension to 2^24 groups and the grid to 2^28 groups.
static const char exec_kernels[] = R"(
#include <metal_stdlib>
using namespace metal;
// R86-18: exec_metal.m passes XN_RT_SANITIZE (XNATIVE_RT_SANITIZE, default 1) as a preprocessor macro.
#ifndef XN_RT_SANITIZE
#define XN_RT_SANITIZE 1
#endif
// MetalFX auto exposure reduces the whole input. A single infinite
// highlight must not poison its history. Leave every finite channel alone.
// bad: pixels this frame's repair changed, for the alarm: [0] not finite, [1] negative. Only a repaired pixel pays for it.
// MetalFX also ends each channel by itself at about 7,500 times the mean brightness, so orange street lamps came out green at night. [4] is a
// limit in times the mean (float, 0 none): brighter pixels are dimmed in all channels together. [5] is the mean of the logarithm, from the picture before;
// a pixel over it asks this picture, too, so that a cut from night to day does not dim the day.
static float log_mean(texture2d<float, access::read> src, uint2 n) {
  float s = 0; const float2 size = float2(src.get_width(), src.get_height());
  for (uint y = 0; y < n.y; y++) for (uint x = 0; x < n.x; x++) {
    const float3 c = src.read(uint2((float2(x, y) + 0.5f) / float2(n) * size)).rgb; const float l = dot(c, float3(0.2126f, 0.7152f, 0.0722f));
    s += log(isfinite(l) ? clamp(l, 1e-6f, 65504.0f) : 1.0f);
  }
  return exp(s / float(n.x * n.y));
}
// For the log: the place of the last pixel that was not finite, x + 1 and y << 16, and its four values. Its cause belongs repaired where it is drawn, here it only turns black.
static void note_bad(device atomic_uint *bad, uint2 p, float4 v) {
  for (int k = 0; k < 4; k++) atomic_store_explicit(bad + 8 + k, as_type<uint>(v[k]), memory_order_relaxed);
  atomic_store_explicit(bad + 6, (p.x + 1u) | p.y << 16, memory_order_relaxed);
}
kernel void finite_hdr(texture2d<float, access::read> src [[texture(0)]],
                       texture2d<float, access::write> dst [[texture(1)]],
                       device atomic_uint *bad [[buffer(0)]],
                       uint2 p [[thread_position_in_grid]]) {
  float4 v = src.read(p);
  if (p.x + p.y == 0u && atomic_load_explicit(bad + 2, memory_order_relaxed)) { atomic_store_explicit(bad + 2, 0u, memory_order_relaxed); v = float4(as_type<float>(0x7fc00000u)); }   // XNATIVE_ALARM_PLANT=colour
  if (any(!isfinite(v))) { atomic_fetch_add_explicit(bad, 1u, memory_order_relaxed); note_bad(bad, p, v); }
  v = select(select(float4(0), float4(1), v > 0), v, isfinite(v));
  const float times = ((device const float *)bad)[4];   // plain reads: atomic ones in every pixel took the pass from 0.015 to 0.14 ms
  if (times > 0.0f) {
    const float mean = ((device const float *)bad)[5], hi = max3(v.r, v.g, v.b);
    if (p.x + p.y == 0u) {   // few points, smoothed over some pictures; a jump counts at once
      const float now = log_mean(src, uint2(16, 9)); const bool jump = !(mean > 0.0f) || now > 2.0f * mean || now < 0.5f * mean;
      atomic_store_explicit(bad + 5, as_type<uint>(jump ? now : mix(mean, now, 0.15f)), memory_order_relaxed);
    }
    if (hi > times * mean) { const float limit = times * max(mean, 0.5f * log_mean(src, uint2(16, 9))); if (hi > limit) v.rgb *= limit / hi; }
  }
  dst.write(v, p);
}

// W19-F1: FSR4 prepare_color.metal has no NaN/Inf management (log(1 + c * e * 150)).
// Map NaN and negative values to 0.0 and +Inf to 65504.0 (max finite fp16, preserving bright HDR highlights).
kernel void finite_hdr_fsr4(texture2d<float, access::read> src [[texture(0)]],
                            texture2d<float, access::write> dst [[texture(1)]],
                            device atomic_uint *bad [[buffer(0)]],
                            uint2 p [[thread_position_in_grid]]) {
  if (p.x >= dst.get_width() || p.y >= dst.get_height()) return;
  float4 v = src.read(p);
  if (p.x + p.y == 0u && atomic_load_explicit(bad + 2, memory_order_relaxed)) { atomic_store_explicit(bad + 2, 0u, memory_order_relaxed); v = float4(as_type<float>(0x7fc00000u)); }   // XNATIVE_ALARM_PLANT=colour
  if (any(!isfinite(v))) { atomic_fetch_add_explicit(bad, 1u, memory_order_relaxed); note_bad(bad, p, v); }
  else if (any(v < 0.0f)) atomic_fetch_add_explicit(bad + 1, 1u, memory_order_relaxed);
  float4 clean = select(select(float4(0.0f), float4(65504.0f), v > 0.0f), max(v, float4(0.0f)), isfinite(v));
  dst.write(clean, p);
}

// Guest bits are A:R:G:B from high to low. Convert only at the
// buffer boundary, preserving row padding, subregions and slice pitch.
kernel void transfer4444(device uchar *packed [[buffer(0)]],
                         device uchar4 *rgba [[buffer(1)]],
                         constant ulong *args [[buffer(2)]],
                         uint3 p [[thread_position_in_grid]]) {
  device uchar *b = packed + p.z * args[1] + p.y * args[0] + 2 * p.x;
  ulong i = (p.z * args[3] + p.y) * args[2] + p.x;
  if (args[4]) {
    ushort4 q = (ushort4(rgba[i]) + 8) / 17;
    b[0] = uchar(q.b | (q.g << 4));
    b[1] = uchar(q.r | (q.a << 4));
  } else {
    rgba[i] = uchar4(b[1] & 15, b[0] >> 4, b[0] & 15, b[1] >> 4) * 17;
  }
}

struct Record { device const uint *at; device uint *dst; uint kind, op; }; // kind&0xff: 0 draw, 1 groups (+(wave_split<<8)), 2 rect draw, 3 indexed rect draw, 4 mesh 1D groups (console {X,_,_} -> {X,1,1}), 5 to 8 triangles widened (exec_ind_plan.h)
kernel void over(constant Record *r [[buffer(0)]], device atomic_uint *count [[buffer(1)]], uint i [[thread_position_in_grid]]) {
  const Record rec = r[i];
  const uint kbase = rec.kind & 0xffu;
  const bool groups = kbase == 1u;
  const uint zmul = (groups && (rec.kind >> 8) > 1u) ? (rec.kind >> 8) : 1u;
  device const uint *a = rec.at;
  device uint *d = rec.dst;
  if (!a) {                                   // unmapped guest args VA: nothing runs (direct mode skips the draw)
    d[0] = 0u; d[1] = 0u; d[2] = 0u;
    if (!groups && kbase != 4u && kbase != 9u) { d[3] = 0u; d[4] = 0u; }
    return;
  }
  if (kbase == 4u || kbase == 9u) {           // console mesh launch is 1D: only dword 0 is read; 9: EXEC_WIDE_MESH_SLICES copies of each group
    const uint gx = a[0];
    if (gx <= 0x1000000u) {
      d[0] = kbase == 9u ? gx * 3u : gx; d[1] = 1u; d[2] = 1u;
    } else {
      d[0] = 0u; d[1] = 0u; d[2] = 0u;
      atomic_fetch_add_explicit(&count[0], 1u, memory_order_relaxed);
      atomic_fetch_min_explicit(&count[1], rec.op, memory_order_relaxed);
    }
    return;
  }
  const uint a0 = a[0], a1 = a[1], a2 = a[2];
  const uint n = kbase >= 7u ? (a0 < 3u ? 0u : (a0 - 2u) * 3u) : kbase >= 5u ? (a0 / 3u) * 3u : kbase >= 2u ? (a0 / 3u) * 6u : a0;
  const ulong a2z64 = groups ? (ulong(a2) * ulong(zmul)) : ulong(a2);
  const uint a2z = uint(a2z64);
  const uint3 w = uint3(n, a1, groups ? a2z : 1u);
  const ulong xy = ulong(w.x) * w.y;
  const bool fits = groups
      ? (a2z64 <= 0x1000000ul && all(w <= 0x1000000u) && (!w.z || (xy <= (1ul << 28) && xy * w.z <= (1ul << 28))))
      : (xy <= (1ul << 26));
  if (fits) {
    d[0] = n; d[1] = a1; d[2] = groups ? a2z : a2;
    if (!groups) {
      const uint a4 = a[4];
      d[3] = kbase == 3u || kbase == 6u || kbase == 8u ? a4 : a[3];
      d[4] = a4;
    }
  } else {
    d[0] = 0u; d[1] = 0u; d[2] = 0u;
    if (!groups) { d[3] = 0u; d[4] = 0u; }
    atomic_fetch_add_explicit(&count[0], 1u, memory_order_relaxed);
    atomic_fetch_min_explicit(&count[1], rec.op, memory_order_relaxed);
  }
}
kernel void bytes(device const uchar *from [[buffer(0)]], device uchar *to [[buffer(1)]], uint i [[thread_position_in_grid]]) { to[i] = from[i]; }
// MC2-LIVEEXEC export step (plan (a), the model's ExportMode::DiffUnit): one thread per atomic unit (unit bytes,
// aligned in guest VA) of the span [va, va + n). If the converted bytes (after) differ from the before image anywhere in
// the unit, the unit is stored to guest: one aligned store for a whole unit of 1/2/4/8 bytes (aligned: the guest
// pointer's alignment matches VA's), else bytewise (16+ byte units, or a unit cut by the span's ends).
struct DiffArgs { ulong n, va, unit, aligned; };
kernel void diff_units(device const uchar *after [[buffer(0)]], device const uchar *before [[buffer(1)]], device uchar *guest [[buffer(2)]],
                       device const DiffArgs *a [[buffer(3)]], uint i [[thread_position_in_grid]]) {
  const ulong u0 = (a->va & ~(a->unit - 1)) + ulong(i) * a->unit;
  const ulong lo = u0 > a->va ? u0 : a->va, end = a->va + a->n, hi = u0 + a->unit < end ? u0 + a->unit : end;
  if (lo >= hi) return;
  bool changed = false;
  for (ulong k = lo; k < hi; k++) changed = changed || after[k - a->va] != before[k - a->va];
  if (!changed) return;
  device const uchar *s = after + (lo - a->va);
  device uchar *g = guest + (lo - a->va);
  if (lo == u0 && hi == u0 + a->unit && a->aligned != 0) {
    if (a->unit == 1) { g[0] = s[0]; return; }
    if (a->unit == 2) { *(device ushort *)g = ushort(uint(s[0]) | uint(s[1]) << 8); return; }
    if (a->unit == 4) { *(device uint *)g = uint(s[0]) | uint(s[1]) << 8 | uint(s[2]) << 16 | uint(s[3]) << 24; return; }
    if (a->unit == 8) {
      ulong v = 0;
      for (uint b = 0; b < 8; b++) v |= ulong(s[b]) << (8 * b);
      *(device ulong *)g = v;
      return;
    }
  }
  for (ulong k = 0; k < hi - lo; k++) g[k] = s[k];
}
kernel void fill(constant uint *words [[buffer(0)]], device uint *to [[buffer(1)]], uint i [[thread_position_in_grid]]) { to[i] = words[i & 3]; }
struct Clock { ulong ticks, ours, theirs; uint bytes; };           // ours: ticks a second of the GPU's clock; theirs: of the label's
kernel void clock(device const Clock *c [[buffer(0)]], device uint *to [[buffer(1)]]) {
  ulong t = c->ticks / c->ours * c->theirs + c->ticks % c->ours * c->theirs / c->ours;
  to[0] = uint(t); if (c->bytes == 8) to[1] = uint(t >> 32);
}
kernel void binary(device ulong *from [[buffer(0)]], device ulong *to [[buffer(1)]], uint i [[thread_position_in_grid]]) { to[i] = from[i] != 0; }
// exec_size_net.inc. a: 8 words an emitter, the first is the thread groups of its jobs. c: most groups, emitter records there are (0: not looked at), most shapes, most of the second count.
// rec: the records, 0x58c bytes each. said: 0 to 2 sizes over the limit, one emitter, its size; 4 to 7 broken records, one emitter, its two counts.
kernel void size_net(device uint *a [[buffer(0)]], constant uint4 &c [[buffer(1)]], device atomic_uint *said [[buffer(2)]], device const uint *rec [[buffer(3)]], uint i [[thread_position_in_grid]]) {
  const uint x = a[i * 8u];
  if (x == 0u) return;
  const uint shapes = i < c.y ? rec[i * 355u + 136u] : 0u, second = i < c.y ? rec[i * 355u + 313u] : 0u;
  const bool wild = x > c.x, broken = shapes > c.z || second > c.w;
  if (!wild && !broken) return;
  a[i * 8u] = 0u;
  if (wild && atomic_fetch_add_explicit(&said[0], 1u, memory_order_relaxed) == 0u) { atomic_store_explicit(&said[1], i, memory_order_relaxed); atomic_store_explicit(&said[2], x, memory_order_relaxed); }
  if (broken && atomic_fetch_add_explicit(&said[4], 1u, memory_order_relaxed) == 0u) { atomic_store_explicit(&said[5], i, memory_order_relaxed); atomic_store_explicit(&said[6], shapes, memory_order_relaxed); atomic_store_explicit(&said[7], second, memory_order_relaxed); }
}
kernel void counts_inside(device ulong *from [[buffer(0)]], device ulong *to [[buffer(1)]], constant uint4 &a [[buffer(2)]]) {
  ulong all = 0;   // one thread: a = how many results, how many of the slots after the first belong to it too, binary
  for (uint k = 0; k <= a.y; k++) all += from[k];
  for (uint k = 0; k < a.x; k++) { const ulong v = k ? from[k] : all; to[k] = a.z ? ulong(v != 0) : v; }
}
kernel void counts(device ulong *from [[buffer(0)]], device ulong *to [[buffer(1)]], uint i [[thread_position_in_grid]]) { to[i] = from[i]; }
struct BlitArgs { uint sw, sh, dw, dh; };
kernel void blit2d(constant BlitArgs &a [[buffer(0)]], texture2d<float, access::sample> src [[texture(0)]], texture2d<float, access::write> dst [[texture(1)]], uint2 gid [[thread_position_in_grid]]) {
  if (gid.x >= a.dw || gid.y >= a.dh) return;
  if (a.sw == a.dw && a.sh == a.dh && src.get_width() >= a.sw && src.get_height() >= a.sh) {
    dst.write(src.read(gid), gid);
    return;
  }
  constexpr sampler s(coord::pixel, address::clamp_to_edge, filter::linear);
  const float2 scale = float2(float(a.sw) / float(a.dw), float(a.sh) / float(a.dh));
  dst.write(src.sample(s, (float2(gid) + 0.5f) * scale), gid);
}
struct BlitVOut { float4 pos [[position]]; float2 uv; };
vertex BlitVOut blit2d_vs(uint vid [[vertex_id]]) {
  BlitVOut o;
  float2 p = float2((vid == 1u) ? 3.0f : -1.0f, (vid == 2u) ? 3.0f : -1.0f);
  o.pos = float4(p, 0.0f, 1.0f);
  o.uv = float2(p.x * 0.5f + 0.5f, 0.5f - p.y * 0.5f);
  return o;
}
fragment float4 blit2d_fs(BlitVOut in [[stage_in]],
                          constant BlitArgs &a [[buffer(0)]],
                          texture2d<float, access::sample> src [[texture(0)]]) {
  constexpr sampler s(coord::pixel, address::clamp_to_edge, filter::linear);
  const float2 xy = in.uv * float2(float(a.sw), float(a.sh));
  if (a.sw == a.dw && a.sh == a.dh && src.get_width() >= a.sw && src.get_height() >= a.sh) {
    return src.read(uint2(xy));
  }
  return src.sample(s, xy);
}
// xn_wires_after.inc. a0: metres from the wire's middle, half its width in metres, the game's fade with distance. The covered share is that of a pixel with a soft edge (a tent one pixel wide on each side).
// Like the game, wires under a pixel get up to half as much again as their true width.
struct WireIn { float4 pos [[position]]; float4 a0 [[user(a0)]]; };
static float wire_tent(float x) { x = clamp(x, -1.0f, 1.0f); return x < 0 ? 0.5f * (1 + x) * (1 + x) : 1 - 0.5f * (1 - x) * (1 - x); }
fragment float2 wire_cover_fs(WireIn in [[stage_in]]) {
  const float metre = max(length(float2(dfdx(in.a0.x), dfdy(in.a0.x))), 1e-9f), u = abs(in.a0.x) / metre, w = in.a0.y / metre, h = w + 0.5f * min(w, 0.5f);
  const float c = (wire_tent(u + h) - wire_tent(u - h)) * saturate(in.a0.z);
  return float2(c, c > 0.004f ? in.pos.z : 0.0f);
}
struct WireArgs { float2 out, drawn, shift; float dark, left; };
template <typename D> float4 wire_over(float2 xy, constant WireArgs &a, texture2d<float, access::read> cover, D scene) {
  const uint2 p = uint2(xy);
  const float2 wire = cover.read(p).xy;
  float c = min(wire.x * a.dark, 1.0f);
  if (c < 0.004f) discard_fragment();
  // The drawn depth has the upscaler's shift in it, the wire has not. A wire is hidden by the share of the four drawn pixels around it that are in front (1 near, 0 far).
  const float z = wire.y * 1.005f;
  const float2 q = xy / a.out * a.drawn + a.shift - 0.5f, f = fract(q); const int2 i = int2(floor(q)), last = int2(a.drawn) - 1;
  float hid = 0;
  for (int k = 0; k < 4; k++) {
    const int2 o = int2(k & 1, k >> 1);
    if (float4(scene.read(uint2(clamp(i + o, int2(0), last)))).x > z) hid += (o.x ? f.x : 1 - f.x) * (o.y ? f.y : 1 - f.y);
  }
  c *= 1 - hid;
  // Mixed as the eye sees it, not in plain light: else a thin wire before a bright sky all but goes away. The answer multiplies what is there.
  return float4(float3(pow(mix(1.0f, pow(a.left, 1 / 2.2f), c), 2.2f)), 1.0f);
}
fragment float4 wire_over_fs_depth(BlitVOut in [[stage_in]], constant WireArgs &a [[buffer(0)]], texture2d<float, access::read> cover [[texture(0)]], depth2d<float, access::read> scene [[texture(1)]]) { return wire_over(in.pos.xy, a, cover, scene); }
fragment float4 wire_over_fs_float(BlitVOut in [[stage_in]], constant WireArgs &a [[buffer(0)]], texture2d<float, access::read> cover [[texture(0)]], texture2d<float, access::read> scene [[texture(1)]]) { return wire_over(in.pos.xy, a, cover, scene); }
// "set WIRES_COUNT 1": the same, and what came of the wires: n[0] pixels a wire covers before the drawn depth hides it, n[1] pixels darkened by a tenth or more, n[2] the top row of the picture, wire or
// not, which must come to its width: it proves that counting works.
template <typename D> float4 wire_count(float2 xy, constant WireArgs &a, device atomic_uint *n, texture2d<float, access::read> cover, D scene) {
  const uint2 p = uint2(xy);
  if (p.y == 0) atomic_fetch_add_explicit(n + 2, 1u, memory_order_relaxed);
  if (cover.read(p).x * a.dark >= 0.004f) atomic_fetch_add_explicit(n, 1u, memory_order_relaxed);
  const float4 c = wire_over(xy, a, cover, scene);
  if (c.y < 0.9f) atomic_fetch_add_explicit(n + 1, 1u, memory_order_relaxed);
  return c;
}
fragment float4 wire_count_fs_depth(BlitVOut in [[stage_in]], constant WireArgs &a [[buffer(0)]], device atomic_uint *n [[buffer(1)]], texture2d<float, access::read> cover [[texture(0)]], depth2d<float, access::read> scene [[texture(1)]]) { return wire_count(in.pos.xy, a, n, cover, scene); }
fragment float4 wire_count_fs_float(BlitVOut in [[stage_in]], constant WireArgs &a [[buffer(0)]], device atomic_uint *n [[buffer(1)]], texture2d<float, access::read> cover [[texture(0)]], texture2d<float, access::read> scene [[texture(1)]]) { return wire_count(in.pos.xy, a, n, cover, scene); }
struct WireGuide { float4x4 back; float x, y, a, b, w, pad; packed_float2 mv; };
kernel void wire_guide(constant WireGuide &g [[buffer(0)]], texture2d<float> cover [[texture(0)]], texture2d<float, access::read_write> depth [[texture(1)]], texture2d<float, access::write> motion [[texture(2)]],
                       uint2 p [[thread_position_in_grid]]) {
  const float2 size = float2(depth.get_width(), depth.get_height());
  if (any(p >= uint2(size))) return;
  constexpr sampler s(coord::normalized, address::clamp_to_edge, filter::linear);
  const float2 uv = (float2(p) + 0.5f) / size, px = 1.0f / float2(cover.get_width(), cover.get_height());
  float z = 0;   // the nearest wire in this pixel or just beside it: a strip a little wider than the wire
  for (int k = 0; k < 5; k++) {
    const float4 v = cover.gather(s, uv + (k ? 2.0f * px * float2(k & 1 ? 1 : -1, k & 2 ? 1 : -1) : 0.0f), int2(0), component::y);
    z = max(z, max(max(v.x, v.y), max(v.z, v.w)));
  }
  if (z <= depth.read(p).x * 1.005f) return;
  const float2 ndc = float2(uv.x * 2 - 1, 1 - uv.y * 2);
  const float far = g.b / (z * g.w - g.a);
  const float4 was = g.back * float4(ndc.x * g.w * far / g.x, ndc.y * g.w * far / g.y, far, 1);
  if (!(abs(was.w) > 1e-4f) || (was.w > 0) != (g.w * far > 0)) return;
  const float2 mv = (was.xy / was.w - ndc) * float2(0.5f, -0.5f) * size / float2(g.mv);
  if (!all(isfinite(mv)) || any(abs(mv) > 512.0f)) return;
  depth.write(float4(z), p); motion.write(float4(mv, 0, 0), p);
}
struct ExecViewRow { ulong read, write; uint word1, word3, levels, generation; };
struct ViewRowPatch { ulong read, write, msc_read, msc_write; uint row, gen, has_write, mode; uint word1, word3, levels, _pad; };
struct MscDescPatchEntry { ulong gpuVA, texViewId, metadata; };
// mode: 0 = PFV upgrade (live non-lazy rows only), 1 = GPU-ordered demat (set lazy bit),
//       2 = GPU-ordered remat (clear lazy bit), 3 = GPU-ordered staged RO publish restore.
kernel void patch_view_rows(constant uint &n [[buffer(0)]],
                            const device ViewRowPatch *p [[buffer(1)]],
                            device ExecViewRow *views [[buffer(2)]],
                            device MscDescPatchEntry *mscViews [[buffer(3)]],
                            constant uint &viewRows [[buffer(4)]],
                            uint gid [[thread_position_in_grid]]) {
  if (gid >= n) return;
  const ViewRowPatch q = p[gid];
  if (views[q.row].generation != q.gen) return;
  const ulong mr = q.msc_read ? q.msc_read : q.read;
  const ulong mw = q.msc_write ? q.msc_write : q.write;
  if (q.mode == 0u) {
    if ((views[q.row].levels & 0x80000000u) == 0u) {
      views[q.row].read = q.read;
      mscViews[q.row].texViewId = mr;
      if (q.has_write) {
        views[q.row].write = q.write;
        mscViews[viewRows + q.row].texViewId = mw;
      }
    }
  } else if (q.mode == 1u) {
    views[q.row].read = q.read;
    mscViews[q.row].texViewId = mr;
    if (q.has_write) {
      views[q.row].write = q.write;
      mscViews[viewRows + q.row].texViewId = mw;
    }
    views[q.row].levels |= 0x80000000u;
  } else if (q.mode == 2u) {
    views[q.row].read = q.read;
    mscViews[q.row].texViewId = mr;
    if (q.has_write) {
      views[q.row].write = q.write;
      mscViews[viewRows + q.row].texViewId = mw;
    }
    views[q.row].levels &= 0x7fffffffu;
  } else if (q.mode == 3u) {
    views[q.row].read = q.read;
    views[q.row].word1 = q.word1;
    views[q.row].word3 = q.word3;
    views[q.row].levels = q.levels;
    mscViews[q.row].texViewId = mr;
  }
}
)"
#define XN_HDR_CORE(...) #__VA_ARGS__
#include "exec_hdr_core.h"
#undef XN_HDR_CORE
R"(
// srgb0: 0 as it is, 1 linear to sRGB, more: an HDR10 plane, nits of white in the low half, hundredths of the gamma in the high one (xnHdrWord).
struct CompArgs { uint has0, has1, srgb0, srgb1, dw, dh, sharpen; };
static inline float3 comp_pq_to_edr(float3 pq, uint word) {
  const float white = float(word & 0xffffu), gamma = float(word >> 16) / 100.0f;
  const float r = xnPqNits(pq.r) / white, g = xnPqNits(pq.g) / white, b = xnPqNits(pq.b) / white;
  return float3(xnHdrOut(xnHdrRed(r, g, b), gamma), xnHdrOut(xnHdrGreen(r, g, b), gamma), xnHdrOut(xnHdrBlue(r, g, b), gamma));
}
// Five-tap RCAS in perceptual SDR. The same negative lobe is used for all
// channels. Limit to the local envelope as well as the signal rails, so
// silhouettes and fine highlights never acquire a new extremum.
static inline float3 comp_rcas(texture2d<float> t, uint2 q, half3 c) {
  uint2 hi = uint2(t.get_width(), t.get_height()) - 1u;
  half3 n = half3(t.read(uint2(q.x, max(q.y, 1u) - 1u)).rgb);
  half3 s = half3(t.read(uint2(q.x, min(q.y + 1u, hi.y))).rgb);
  half3 w = half3(t.read(uint2(max(q.x, 1u) - 1u, q.y)).rgb);
  half3 e = half3(t.read(uint2(min(q.x + 1u, hi.x), q.y)).rgb);
  half3 lo = min(min(n, s), min(w, e)), mx = max(max(n, s), max(w, e));
  half3 limit = min(lo / max(mx, 0.001h), (1.h - mx) / max(1.h - lo, 0.001h));
  half gain = 0.625h * min(0.75h, min(limit.r, min(limit.g, limit.b)));
  half3 delta = c - 0.25h * ((n + s) + (w + e));
  return float3(clamp(c + delta * (gain / (1.h - gain)), min(lo, c), max(mx, c)));
}
static inline float3 comp_lin_to_srgb(float3 x) {
  x = saturate(x);
  float3 lo = x * 12.92f;
  float3 hi = 1.055f * pow(max(x, float3(1e-7f)), float3(1.0f / 2.4f)) - 0.055f;
  return select(hi, lo, x <= 0.0031308f);
}
static inline float3 comp_upscale_cr(texture2d<float, access::sample> t, sampler s, float2 uv, uint mode) {
  float2 texSize = float2(t.get_width(), t.get_height());
  float2 invTex = 1.0f / texSize;
  float2 samplePos = uv * texSize;
  float2 texPos1 = floor(samplePos - 0.5f) + 0.5f;
  float2 f = samplePos - texPos1;
  float2 f2 = f * f;
  float2 f3 = f2 * f;
  float2 w0 = f2 - 0.5f * (f3 + f);
  float2 w1 = 1.5f * f3 - 2.5f * f2 + 1.0f;
  float2 w3 = 0.5f * (f3 - f2);
  float2 w2 = 1.0f - w0 - w1 - w3;
  float2 w12 = w1 + w2;
  float2 offset12 = w2 / max(w12, float2(1e-5f));
  float2 tc0  = (texPos1 - 1.0f) * invTex;
  float2 tc12 = (texPos1 + offset12) * invTex;
  float2 tc3  = (texPos1 + 2.0f) * invTex;
  half3 cT = half3(t.sample(s, float2(tc12.x, tc0.y)).rgb);
  half3 cL = half3(t.sample(s, float2(tc0.x,  tc12.y)).rgb);
  half3 cC = half3(t.sample(s, float2(tc12.x, tc12.y)).rgb);
  half3 cR = half3(t.sample(s, float2(tc3.x,  tc12.y)).rgb);
  half3 cB = half3(t.sample(s, float2(tc12.x, tc3.y)).rgb);
  half wT = half(w12.x * w0.y);
  half wL = half(w0.x  * w12.y);
  half wC = half(w12.x * w12.y);
  half wR = half(w3.x  * w12.y);
  half wB = half(w12.x * w3.y);
  half3 cr = saturate((cT * wT + cL * wL + cC * wC + cR * wR + cB * wB) / (wT + wL + wC + wR + wB));
  if (mode == 2u) {
    half3 lo = min(min(cT, cB), min(cL, cR));
    half3 mx = max(max(cT, cB), max(cL, cR));
    half3 lo5 = min(lo, cr), mx5 = max(mx, cr);
    half3 delta = cr - 0.25h * ((cT + cB) + (cL + cR));
    half3 limit = min(lo5 / max(mx5, 0.001h), (1.h - mx5) / max(1.h - lo5, 0.001h));
    half lim_s = min(0.75h, min(limit.r, min(limit.g, limit.b)));
    half anti_halo = 1.h / (1.h + 4.h * max(abs(delta.g) - 0.08h, 0.h));
    half gain = 0.50h * lim_s * anti_halo;
    cr = saturate(cr + delta * (gain / (1.h - gain)));
  }
  return float3(cr);
}
kernel void comp2d(constant CompArgs &p [[buffer(0)]],
                   texture2d<float, access::sample> t0 [[texture(0)]],
                   texture2d<float, access::sample> t1 [[texture(1)]],
                   texture2d<float, access::write> dst [[texture(2)]],
                   uint2 gid [[thread_position_in_grid]]) {
  if (gid.x >= p.dw || gid.y >= p.dh) return;
  constexpr sampler s(mag_filter::linear, min_filter::linear, address::clamp_to_edge);
  const float2 inv_dim = 1.0f / float2(float(p.dw), float(p.dh));
  const float2 uv = (float2(gid) + 0.5f) * inv_dim;
  float4 c = float4(0.0f, 0.0f, 0.0f, 1.0f);
  if (p.has0) {
    bool same = (t0.get_width() == p.dw && t0.get_height() == p.dh);
    if (!same && p.sharpen >= 2u) {
      c = float4(comp_upscale_cr(t0, s, uv, p.sharpen), 1.0f);
    } else {
      c = same ? t0.read(gid) : t0.sample(s, uv);
      if (p.sharpen == 1u && same)
        c.rgb = comp_rcas(t0, gid, half3(c.rgb));
    }
    if (p.srgb0 > 1u) c.rgb = comp_pq_to_edr(c.rgb, p.srgb0);
    else if (p.srgb0) c.rgb = comp_lin_to_srgb(c.rgb);
  }
  if (p.has1) {
    float4 ui = (t1.get_width() == p.dw && t1.get_height() == p.dh) ? t1.read(gid) : t1.sample(s, uv);
    if (p.srgb1) ui.rgb = comp_lin_to_srgb(ui.rgb);
    c.rgb = fma(c.rgb, 1.0f - ui.a, ui.rgb);
  }
  dst.write(float4(c.rgb, 1.0f), gid);
}
// R86-58 comp2d_pair (XNATIVE_P2_TILED, async present2 with frame generation): the interpolated-frame comp2d (plane a
// -> dsta) and the real-frame comp2d (plane b -> dstb) that present2 encodes back to back, with no barrier between them,
// into one encoder, as one dispatch. Each plane runs comp2d's statements on its own t0 / has0 / srgb0; the composite
// size, sharpen and the UI plane (has1, srgb1, t1) are common to both, so the UI texel is fetched and converted once
// and composited onto both (comp2d fetches it once per dispatch: the same texture, uv and sampler give the same
// value). Statement copies of comp2d are text-guarded by tests/unit/test_p2_tiled_math.cpp; XNATIVE_P2_TILED_CHECK=1
// compares both outputs bit for bit with two comp2d dispatches on the GPU.
struct CompPairArgs { uint has0a, srgb0a, has0b, srgb0b, has1, srgb1, dw, dh, sharpen, pad0, pad1, pad2; };
static inline float4 comp_pair_plane(texture2d<float, access::sample> t0, sampler s, float2 uv, uint2 gid, uint has0,
                                     uint srgb0, uint dw, uint dh, uint sharpen) {
  float4 c = float4(0.0f, 0.0f, 0.0f, 1.0f);
  if (has0) {
    bool same = (t0.get_width() == dw && t0.get_height() == dh);
    if (!same && sharpen >= 2u) {
      c = float4(comp_upscale_cr(t0, s, uv, sharpen), 1.0f);
    } else {
      c = same ? t0.read(gid) : t0.sample(s, uv);
      if (sharpen == 1u && same)
        c.rgb = comp_rcas(t0, gid, half3(c.rgb));
    }
    if (srgb0 > 1u) c.rgb = comp_pq_to_edr(c.rgb, srgb0);
    else if (srgb0) c.rgb = comp_lin_to_srgb(c.rgb);
  }
  return c;
}
kernel void comp2d_pair(constant CompPairArgs &p [[buffer(0)]],
                        texture2d<float, access::sample> t0a [[texture(0)]],
                        texture2d<float, access::sample> t1 [[texture(1)]],
                        texture2d<float, access::write> dsta [[texture(2)]],
                        texture2d<float, access::sample> t0b [[texture(3)]],
                        texture2d<float, access::write> dstb [[texture(4)]],
                        uint2 gid [[thread_position_in_grid]]) {
  if (gid.x >= p.dw || gid.y >= p.dh) return;
  constexpr sampler s(mag_filter::linear, min_filter::linear, address::clamp_to_edge);
  const float2 inv_dim = 1.0f / float2(float(p.dw), float(p.dh));
  const float2 uv = (float2(gid) + 0.5f) * inv_dim;
  float4 ca = comp_pair_plane(t0a, s, uv, gid, p.has0a, p.srgb0a, p.dw, p.dh, p.sharpen);
  float4 cb = comp_pair_plane(t0b, s, uv, gid, p.has0b, p.srgb0b, p.dw, p.dh, p.sharpen);
  if (p.has1) {
    float4 ui = (t1.get_width() == p.dw && t1.get_height() == p.dh) ? t1.read(gid) : t1.sample(s, uv);
    if (p.srgb1) ui.rgb = comp_lin_to_srgb(ui.rgb);
    ca.rgb = fma(ca.rgb, 1.0f - ui.a, ui.rgb);
    cb.rgb = fma(cb.rgb, 1.0f - ui.a, ui.rgb);
  }
  dsta.write(float4(ca.rgb, 1.0f), gid);
  dstb.write(float4(cb.rgb, 1.0f), gid);
}
// R86-67B comp2d_pair_fast (XNATIVE_COMP2D_FAST, default 1): comp2d_pair for the Retina fused_plane0 case only. The
// host (exec_p2_tiled.h xn_p2_pair_fast_ok) selects it when has0a = has0b = 1, srgb0a = srgb0b = 0, sharpen == 2 and
// t0a / t0b have the same size, which differs from the composite size; there both comp_pair_plane calls take
// comp_upscale_cr(.., 2) and nothing else, so those decisions are compile-time here (no has0 / same / sharpen / srgb0
// branches). comp_upscale_cr's tap positions and weights depend only on the texture size and uv, which are equal for
// both planes, so comp_cr_taps computes them once and comp_cr_sharpen2 samples each plane with them. Both are
// statement copies of comp_upscale_cr (text-guarded by tests/unit/test_p2_tiled_math.cpp), so every value equals
// comp2d_pair's bit for bit; XNATIVE_P2_TILED_CHECK=1 checks both outputs against two comp2d dispatches on the GPU.
// t0a / t0b stay texture2d<float> on purpose: the inputs are UNORM8 (guarded BGRA8Unorm, t0 RGBA8Unorm) sampled with a
// bilinear filter, and comp_upscale_cr rounds the float filter result to half in the shader (round to nearest even).
// A texture2d<half> sample returns the filter result already rounded by the texture unit, whose internal filter
// precision and rounding for half returns Apple does not document, so equality with today's half3(float sample) is
// not provable (exact texel centres would match; blended values need not). Kept float so the result stays bit-exact.
struct CompCrTaps { float2 tc0, tc12, tc3; half wT, wL, wC, wR, wB; };
static inline CompCrTaps comp_cr_taps(texture2d<float, access::sample> t, float2 uv) {
  float2 texSize = float2(t.get_width(), t.get_height());
  float2 invTex = 1.0f / texSize;
  float2 samplePos = uv * texSize;
  float2 texPos1 = floor(samplePos - 0.5f) + 0.5f;
  float2 f = samplePos - texPos1;
  float2 f2 = f * f;
  float2 f3 = f2 * f;
  float2 w0 = f2 - 0.5f * (f3 + f);
  float2 w1 = 1.5f * f3 - 2.5f * f2 + 1.0f;
  float2 w3 = 0.5f * (f3 - f2);
  float2 w2 = 1.0f - w0 - w1 - w3;
  float2 w12 = w1 + w2;
  float2 offset12 = w2 / max(w12, float2(1e-5f));
  float2 tc0  = (texPos1 - 1.0f) * invTex;
  float2 tc12 = (texPos1 + offset12) * invTex;
  float2 tc3  = (texPos1 + 2.0f) * invTex;
  half wT = half(w12.x * w0.y);
  half wL = half(w0.x  * w12.y);
  half wC = half(w12.x * w12.y);
  half wR = half(w3.x  * w12.y);
  half wB = half(w12.x * w3.y);
  return CompCrTaps{tc0, tc12, tc3, wT, wL, wC, wR, wB};
}
static inline float3 comp_cr_sharpen2(texture2d<float, access::sample> t, sampler s, thread const CompCrTaps &k) {
  const float2 tc0 = k.tc0, tc12 = k.tc12, tc3 = k.tc3;
  const half wT = k.wT, wL = k.wL, wC = k.wC, wR = k.wR, wB = k.wB;
  half3 cT = half3(t.sample(s, float2(tc12.x, tc0.y)).rgb);
  half3 cL = half3(t.sample(s, float2(tc0.x,  tc12.y)).rgb);
  half3 cC = half3(t.sample(s, float2(tc12.x, tc12.y)).rgb);
  half3 cR = half3(t.sample(s, float2(tc3.x,  tc12.y)).rgb);
  half3 cB = half3(t.sample(s, float2(tc12.x, tc3.y)).rgb);
  half3 cr = saturate((cT * wT + cL * wL + cC * wC + cR * wR + cB * wB) / (wT + wL + wC + wR + wB));
  // comp_upscale_cr's mode == 2u block.
  half3 lo = min(min(cT, cB), min(cL, cR));
  half3 mx = max(max(cT, cB), max(cL, cR));
  half3 lo5 = min(lo, cr), mx5 = max(mx, cr);
  half3 delta = cr - 0.25h * ((cT + cB) + (cL + cR));
  half3 limit = min(lo5 / max(mx5, 0.001h), (1.h - mx5) / max(1.h - lo5, 0.001h));
  half lim_s = min(0.75h, min(limit.r, min(limit.g, limit.b)));
  half anti_halo = 1.h / (1.h + 4.h * max(abs(delta.g) - 0.08h, 0.h));
  half gain = 0.50h * lim_s * anti_halo;
  cr = saturate(cr + delta * (gain / (1.h - gain)));
  return float3(cr);
}
kernel void comp2d_pair_fast(constant CompPairArgs &p [[buffer(0)]],
                             texture2d<float, access::sample> t0a [[texture(0)]],
                             texture2d<float, access::sample> t1 [[texture(1)]],
                             texture2d<float, access::write> dsta [[texture(2)]],
                             texture2d<float, access::sample> t0b [[texture(3)]],
                             texture2d<float, access::write> dstb [[texture(4)]],
                             uint2 gid [[thread_position_in_grid]]) {
  if (gid.x >= p.dw || gid.y >= p.dh) return;
  constexpr sampler s(mag_filter::linear, min_filter::linear, address::clamp_to_edge);
  const float2 inv_dim = 1.0f / float2(float(p.dw), float(p.dh));
  const float2 uv = (float2(gid) + 0.5f) * inv_dim;
  const CompCrTaps k = comp_cr_taps(t0a, uv);   // t0b has t0a's size (host gate)
  float4 ca = float4(comp_cr_sharpen2(t0a, s, k), 1.0f);
  float4 cb = float4(comp_cr_sharpen2(t0b, s, k), 1.0f);
  if (p.has1) {
    float4 ui = (t1.get_width() == p.dw && t1.get_height() == p.dh) ? t1.read(gid) : t1.sample(s, uv);
    if (p.srgb1) ui.rgb = comp_lin_to_srgb(ui.rgb);
    ca.rgb = fma(ca.rgb, 1.0f - ui.a, ui.rgb);
    cb.rgb = fma(cb.rgb, 1.0f - ui.a, ui.rgb);
  }
  dsta.write(float4(ca.rgb, 1.0f), gid);
  dstb.write(float4(cb.rgb, 1.0f), gid);
}
// SDR title cards are blended onto the scene before PresentX. Interpolate the
// clean scene, then restore the pixels affected by the blend at scene resolution.
kernel void fg_title(texture2d<float, access::read> clean [[texture(0)]],
                     texture2d<float, access::read> real [[texture(1)]],
                     texture2d<float, access::read> generated [[texture(2)]],
                     texture2d<float, access::write> dst [[texture(3)]],
                     uint2 gid [[thread_position_in_grid]]) {
  if (gid.x >= dst.get_width() || gid.y >= dst.get_height()) return;
  float3 c = clean.read(gid).rgb, r = real.read(gid).rgb;
  float3 diff = abs(c - r);
  // Final RGB10 -> RGBA8 dither alone changes a channel by up to 1.5
  // codes. Feather low-contrast shadows instead of cutting into the scene.
  float coverage = smoothstep(1.5f, 24.0f, 255.0f * max(diff.r, max(diff.g, diff.b)));
  // A white glyph crossing a clipped highlight has no measurable delta.
  // Keep those highlights on the real frame for the duration of the card.
  coverage = max(coverage, smoothstep(0.92f, 0.99f, min(r.r, min(r.g, r.b))));
  dst.write(float4(mix(generated.read(gid).rgb, r, coverage), 1.0f), gid);
}
// ---- Metal 4 Hardware Raytracing GPU helper kernels ----
struct RtBlasEntry {
  ulong guest_va;
  ulong mtl_res_id;
  ulong prim_ptrs_gpu;
  ulong geom_bases_gpu;
  uint  geom_count;
  uint  total_tris;
  uint  flags;
  uint  indexed_tris;
};
struct RtInstMeta {
  uint  inst_node_ptr;
  uint  word0;
  uint  word1;
  uint  blas_base_shr8;
  ulong blas_prim_ptrs;
  ulong blas_geom_bases;
  uint  blas_geom_count;
  uint  blas_total_tris;
  ulong pad;
};
// Matches MTLIndirectAccelerationStructureInstanceDescriptor (72 bytes, RowMajor 3x4).
struct RtMtlIndirectInst {
  packed_float3 col0;
  packed_float3 col1;
  packed_float3 col2;
  packed_float3 col3;
  uint  options;
  uint  mask;
  uint  ift_offset;
  uint  user_id;
  ulong as_res_id;
};
struct RtBlasSlotAux {
  ulong hdr_sig;
  uint  err_code;
  uint  last_use;
};
struct RtMissDesc {
  ulong blas_va;
  uint  hdr0;
  uint  num_prims;
  uint  end_off;
  uint  root_ptr;
  uint  leaf_off;
  uint  reason;
};
struct RtMissBuf {
  atomic_uint count;
  atomic_uint total_active;
  atomic_uint resolved;
  atomic_uint miss_not_in_ht;
  atomic_uint miss_unindexed;
  uint        pad0;
  uint        pad1;
  uint        pad2;
  RtMissDesc  items[4096];
};
struct RtConvInstArgs {
  ulong window_gpu;
  ulong instances_va;
  ulong blas_hash_gpu;
  ulong slot_aux_gpu;
  ulong out_mtl_gpu;
  ulong out_meta_gpu;
  ulong tlas_guest_va;
  ulong tlas_flags_gpu;
  ulong dummy_blas_res_id;
  ulong miss_buf_gpu;
  uint  inst_count;
  uint  is_ptr_array;
  uint  hash_mask;
  uint  tlas_seq;
  uint  cap_count;
  uint  pad;
};
inline bool rt_g_valid(ulong va) {
  ulong t = va & 0xfffffffffful;
  return (t >> 30) >= 4ul;
}
inline ulong rt_g_host(ulong t, constant ulong *win) {
  t &= 0xfffffffffful;
  return t + win[uint(t >> 30)];
}
inline ulong rt_hash_va(ulong va) {
  ulong x = va >> 8;
  x ^= x >> 33; x *= 0xff51afd7ed558ccdul;
  x ^= x >> 33; x *= 0xc4ceb9fe1a85ec53ul;
  return x ^ (x >> 33);
}
// 64-bit guest BLAS header signature (H4: catches VA reuse in .rpf streaming pools without unmap).
// Exact mirror of execRtBvhHdrSig() in exec_rt_bvh.h.
inline ulong rt_blas_hdr_sig(uint h0, uint h3, uint h10, uint h12, uint h13) {
  ulong a = ulong(h0) | (ulong(h10) << 32);
  ulong b = ulong(h3) | (ulong(h12) << 32);
  ulong c = ulong(h13) * 0x9e3779b97f4a7c15ul;
  ulong x = a ^ (b * 0xbf58476d1ce4e5b9ul) ^ c;
  x ^= x >> 30; x *= 0xbf58476d1ce4e5b9ul;
  x ^= x >> 27; x *= 0x94d049bb133111ebul;
  x ^= x >> 31;
  return x ? x : 1ul;
}
kernel void rt_convert_instances(constant RtConvInstArgs &a [[buffer(0)]],
                                 uint idx [[thread_position_in_grid]]) {
  uint cap = a.cap_count ? a.cap_count : a.inst_count;
  if (idx >= cap) return;
  device RtMtlIndirectInst *out_i = &((device RtMtlIndirectInst *)a.out_mtl_gpu)[idx];
  if (idx >= a.inst_count) {
    // Row-major 3x4 identity matrix: {1,0,0,0, 0,1,0,0, 0,0,1,0}
    out_i->col0 = packed_float3(1.0f, 0.0f, 0.0f);
    out_i->col1 = packed_float3(0.0f, 0.0f, 1.0f);
    out_i->col2 = packed_float3(0.0f, 0.0f, 0.0f);
    out_i->col3 = packed_float3(0.0f, 1.0f, 0.0f);
    out_i->mask = 0u; out_i->options = 0u; out_i->as_res_id = a.dummy_blas_res_id;
    out_i->ift_offset = 0u; out_i->user_id = 0u;
    return;
  }
  constant ulong *win = (constant ulong *)a.window_gpu;
  ulong desc_va = a.instances_va;
  if (a.is_ptr_array) {
    desc_va = *(const device ulong *)rt_g_host(a.instances_va + ulong(idx) * 8ul, win);
  } else {
    desc_va = a.instances_va + ulong(idx) * 64ul;
  }
  device RtInstMeta *out_m = &((device RtInstMeta *)a.out_meta_gpu)[idx];
  if (desc_va < 0x10000ul) {
    out_i->col0 = packed_float3(0.0f); out_i->col1 = packed_float3(0.0f);
    out_i->col2 = packed_float3(0.0f); out_i->col3 = packed_float3(0.0f);
    out_i->mask = 0u; out_i->options = 0u; out_i->as_res_id = a.dummy_blas_res_id;
    out_i->ift_offset = 0u; out_i->user_id = idx;
    out_m->inst_node_ptr = 0xffffffffu; out_m->word0 = 0u; out_m->word1 = 0u;
    out_m->blas_base_shr8 = 0u; out_m->blas_prim_ptrs = 0ul; out_m->blas_geom_bases = 0ul;
    out_m->blas_geom_count = 0u; out_m->blas_total_tris = 0u; out_m->pad = 0ul;
    return;
  }
  const device uint *d = (const device uint *)rt_g_host(desc_va, win);
  uint w12 = d[12]; // InstanceID[23:0] | InstanceMask[31:24]
  uint w13 = d[13]; // InstanceContributionToHitGroupIndex[23:0] | Flags[31:24]
  ulong blas_va = (ulong(d[14]) | (ulong(d[15]) << 32)) & 0xffffffff00ul;
  uint d3d_mask = w12 >> 24;
  uint d3d_flags = w13 >> 24;
  // Map D3D12_RAYTRACING_INSTANCE_FLAGS -> MTLAccelerationStructureInstanceOptions:
  // bit 0: TRIANGLE_CULL_DISABLE -> MTLAccelerationStructureInstanceOptionDisableTriangleCulling (1)
  // bit 1: TRIANGLE_FRONT_CCW    -> MTLAccelerationStructureInstanceOptionTriangleFrontFacingWindingCounterClockwise (2)
  // bit 2: FORCE_OPAQUE          -> MTLAccelerationStructureInstanceOptionOpaque (4)
  // bit 3: FORCE_NON_OPAQUE      -> MTLAccelerationStructureInstanceOptionNonOpaque (8)
  uint mtl_opts = (d3d_flags & 0xfu);
  // Lookup guest BLAS VA in GPU open-addressed hash table (0 = empty, 1 = tombstone)
  const device RtBlasEntry *ht = (const device RtBlasEntry *)a.blas_hash_gpu;
  device RtBlasSlotAux *aux = a.slot_aux_gpu ? (device RtBlasSlotAux *)a.slot_aux_gpu : nullptr;
  ulong res_id = 0ul;
  ulong prim_ptrs = 0ul, geom_bases = 0ul;
  uint gcnt = 0u, ttris = 0u, meta_flags = 0u;
  uint miss_reason = 1u; // 1 = not_in_ht, 2 = unindexed, 3 = sig_mismatch, 4 = perm_bad
  uint h0 = 0u, h3 = 0u, h10 = 0u, h12 = 0u, h13 = 0u;
  bool bh_read = false;
  if (blas_va >= 0x10000ul && d3d_mask != 0u) {
    if (rt_g_valid(blas_va)) {
      const device uint *bh = (const device uint *)rt_g_host(blas_va, win);
      h0  = bh[0];
      h3  = bh[3];
      h10 = bh[10];
      h12 = bh[12];
      h13 = bh[13];
      bh_read = true;
    }
    uint slot = uint(rt_hash_va(blas_va)) & a.hash_mask;
    for (uint probe = 0u; probe < 128u; probe++) {
      uint idx_ht = (slot + probe) & a.hash_mask;
      const device RtBlasEntry &e = ht[idx_ht];
      if (e.guest_va == 0ul) break;
      if (e.guest_va == blas_va && (e.flags & 1u)) {
        if (e.flags & 4u) {
          // Permanently bad/procedural BLAS sentinel (M5/M6): fall back cleanly without flooding missBuf.
          miss_reason = 4u;
          break;
        }
        if (e.total_tris == 0u || ((e.flags & 2u) && e.indexed_tris >= e.total_tris)) {
          bool sig_ok = true;
          if (aux && bh_read) {
            ulong want_sig = aux[idx_ht].hdr_sig;
            if (want_sig != 0ul && want_sig != rt_blas_hdr_sig(h0, h3, h10, h12, h13)) {
              sig_ok = false;
            }
          }
          if (sig_ok) {
            res_id = e.mtl_res_id;
            prim_ptrs = e.prim_ptrs_gpu;
            geom_bases = e.geom_bases_gpu;
            gcnt = e.geom_count;
            ttris = e.total_tris;
            meta_flags = ((e.flags & 8u) >> 2) | ((e.flags & 16u) >> 4);
            if (aux) atomic_fetch_max_explicit((device atomic_uint*)&aux[idx_ht].last_use, a.tlas_seq, memory_order_relaxed); // H2: monotonic LRU timestamp across concurrent queues
          } else {
            miss_reason = 3u; // H4: guest VA reused with a different BLAS header -> trigger rebuild!
          }
        } else {
          miss_reason = 2u;
        }
        break;
      }
    }
  }
  // Compute RDNA2 TLAS instance node pointer from guest TLAS leafNodesOffset (+0x34):
  uint inst_ptr = 0xffffffffu;
  uint inst_root = 0u;
  if (rt_g_valid(a.tlas_guest_va)) {
    const device uint *hdr = (const device uint *)rt_g_host(a.tlas_guest_va, win);
    uint tlas_end = hdr[10];
    uint leaf_off = hdr[0x34u >> 2]; // bytes from tlas_guest_va to leaf/instance nodes
    if (leaf_off >= 0x40u && leaf_off < 0x20000000u) {
      uint node_off = leaf_off + idx * 128u;
      inst_ptr = (node_off >> 3) | 6u;
      if (res_id == 0ul && blas_va >= 0x10000ul && d3d_mask != 0u &&
          tlas_end >= node_off + 128u && rt_g_valid(a.tlas_guest_va + ulong(node_off))) {
        const device uint *inode = (const device uint *)rt_g_host(a.tlas_guest_va + ulong(node_off), win);
        if (inode[15] == uint(blas_va >> 8)) {
          inst_root = inode[14] & 0x3fffffffu;
        }
      }
    }
  }
  if (blas_va >= 0x10000ul && d3d_mask != 0u) {
    device RtMissBuf *mb = a.miss_buf_gpu ? (device RtMissBuf *)a.miss_buf_gpu : nullptr;
    if (mb) atomic_fetch_add_explicit(&mb->total_active, 1u, memory_order_relaxed);
    if (res_id != 0ul) {
      if (mb) atomic_fetch_add_explicit(&mb->resolved, 1u, memory_order_relaxed);
    } else {
      if (a.tlas_flags_gpu != 0ul) {
        // Active instance references an unregistered, unready, reused, or bad BLAS: fall back to software BVH4.
        device atomic_uint *tf = (device atomic_uint *)a.tlas_flags_gpu;
        atomic_fetch_and_explicit(tf, ~1u, memory_order_relaxed);
        atomic_fetch_or_explicit(tf, 4u, memory_order_relaxed);
      }
      if (mb) {
        if (miss_reason == 1u) atomic_fetch_add_explicit(&mb->miss_not_in_ht, 1u, memory_order_relaxed);
        else                   atomic_fetch_add_explicit(&mb->miss_unindexed, 1u, memory_order_relaxed);
        if (miss_reason != 4u) {
          uint mslot = atomic_fetch_add_explicit(&mb->count, 1u, memory_order_relaxed);
          if (mslot < 4096u) {
            device RtMissDesc &md = mb->items[mslot];
            md.blas_va = blas_va;
            md.hdr0 = h0;
            md.num_prims = h3;
            md.end_off = h10;
            md.root_ptr = (inst_root != 0u) ? inst_root : h12;
            md.leaf_off = h13;
            md.reason = miss_reason;
          }
        }
      }
    }
  }
  bool xf_ok = true;
#if XN_RT_SANITIZE
  // R86-18 (XNATIVE_RT_SANITIZE): the only-mode bound (rt_valid_matrix): a NaN / Inf / |m| > 1e10 transform would hand
  // Metal's TLAS builder unbounded instance boxes. Masked out like an unresolved instance (zero transform, mask 0).
  if (res_id != 0ul)
    for (uint j = 0u; j < 12u; j++) xf_ok = xf_ok && (d[j] & 0x7fffffffu) <= as_type<uint>(1e10f);
#endif
  if (res_id != 0ul && xf_ok) {
    // D3D12_RAYTRACING_INSTANCE_DESC layout (64 bytes):
    // [0..11]: float Transform[3][4] (row-major; Metal RowMajor reads 12 floats in exact order)
    out_i->col0 = packed_float3(as_type<float>(d[0]), as_type<float>(d[1]), as_type<float>(d[2]));
    out_i->col1 = packed_float3(as_type<float>(d[3]), as_type<float>(d[4]), as_type<float>(d[5]));
    out_i->col2 = packed_float3(as_type<float>(d[6]), as_type<float>(d[7]), as_type<float>(d[8]));
    out_i->col3 = packed_float3(as_type<float>(d[9]), as_type<float>(d[10]), as_type<float>(d[11]));
    out_i->options = mtl_opts;
    out_i->mask = d3d_mask;
    out_i->as_res_id = res_id;
  } else {
    out_i->col0 = packed_float3(0.0f); out_i->col1 = packed_float3(0.0f);
    out_i->col2 = packed_float3(0.0f); out_i->col3 = packed_float3(0.0f);
    out_i->options = 0u;
    out_i->mask = 0u;
    out_i->as_res_id = a.dummy_blas_res_id;
  }
  out_i->ift_offset = w13 & 0xffffffu;
  out_i->user_id = idx;
  out_m->inst_node_ptr = inst_ptr;
  out_m->word0 = w12;
  out_m->word1 = w13;
  out_m->blas_base_shr8 = uint(blas_va >> 8);
  out_m->blas_prim_ptrs = prim_ptrs;
  out_m->blas_geom_bases = geom_bases;
  out_m->blas_geom_count = gcnt;
  out_m->blas_total_tris = ttris;
  out_m->pad = meta_flags;
}
struct RtExtractBlasArgs {
  ulong window_gpu;
  ulong blas_guest_va;
  ulong out_verts_gpu;
  ulong out_ptrs_gpu;
  ulong out_cnt_gpu;
  ulong out_aux_gpu;
  uint  max_tris;
  uint  hint_root;
  uint  opq_cap;    // 0 = single non-opaque geom; >0 && nonopq_cap==0 = all-opaque; >0 && nonopq_cap>0 = 2-geom split
  uint  nonopq_cap;
  ulong direct_jobs, stats;
  uint direct_count, rehydrate;
};
inline bool rt_valid_node_ptr(uint ptr) {
  if (ptr == 0u || ptr == 0xffffffffu || ptr == 0x3fffffffu) return false;
  uint ntype = ptr & 7u;
  if (ntype > 5u) return false;
  uint off = (ptr >> 3) << 6;
  return off >= 0x40u && off <= 0x1fffffc0u;
}
// Exact mirror of execRtComputeNodeBound() in exec_rt_bvh.h (M7).
inline uint rt_compute_node_bound(uint end_off, uint root_ptr, uint leaf_off, uint parent_off) {
  ulong bound = 0ul;
  if (end_off >= 0x40u && end_off <= 0x20000000u) {
    bound = ulong(end_off);
    if (leaf_off >= 0x40u && end_off > leaf_off) {
      ulong with_internal = ulong(end_off) + ulong(end_off - leaf_off) * 2ul;
      if (with_internal > bound) bound = with_internal;
    }
  }
  if (rt_valid_node_ptr(root_ptr)) {
    ulong r_end = ulong((root_ptr >> 3) << 6) + ((root_ptr & 7u) == 5u ? 128ul : 64ul);
    if (r_end > bound) bound = r_end;
  }
  if (parent_off >= 0x40u && parent_off <= 0x20000000u) {
    if (ulong(parent_off) > bound) bound = ulong(parent_off);
    else if (leaf_off > parent_off && (leaf_off - parent_off) <= (0x20000000u >> 4)) {
      ulong pb = ulong(leaf_off) + (ulong((leaf_off - parent_off) >> 2) << 6);
      if (pb > bound) bound = pb;
    }
  }
  if (bound > 0x20000000ul) bound = 0x20000000ul;
  return uint(bound);
}
// H5: Exact stored leaf vertices (v0, v1, v2) WITHOUT permuting by triangleId.
// Preserves exact winding/det for ALL 6 (b0, b1) permutations and tid==0; rt.c remaps barycentrics from mw.w.
inline void rt_decode_leaf_tri(const device uint4 *p4, uint k,
                               thread float3 &o0, thread float3 &o1, thread float3 &o2) {
  uint4 q0 = p4[0], q1 = p4[1], q2 = p4[2], q3 = p4[3];
  float3 a0 = as_type<float3>(q0.xyz);
  float3 a1 = as_type<float3>(uint3(q0.w, q1.xy));
  float3 a2 = as_type<float3>(uint3(q1.zw, q2.x));
  float3 a3 = as_type<float3>(q2.yzw);
  float3 a4 = as_type<float3>(q3.xyz);
  o0 = (k == 0u) ? a0 : (k == 1u) ? a1 : a2;
  o1 = (k == 0u) ? a1 : (k <= 2u) ? a3 : a4;
  o2 = (k <= 1u) ? a2 : (k == 2u) ? a4 : a0;
}
inline bool rt_vert_ok(float3 v) { return all((as_type<uint3>(v) & 0x7fffffffu) <= as_type<uint>(1e10f)); }
inline void rt_emit_tri(device float *ov, device uint *op, uint idx,
                        float3 o0, float3 o1, float3 o2, uint ptr) {
#if XN_RT_SANITIZE
  // R86-18 (XNATIVE_RT_SANITIZE): the bound of only mode's rt_position_valid. A NaN / Inf / |v| > 1e10 corner read
  // from guest BVH bytes (stale or reused memory, a vertex parked at infinity) would give Metal's BLAS builder an
  // unbounded box; a triangle with NaN corners is inactive, as the extractor's own padding already is.
  if (!(rt_vert_ok(o0) && rt_vert_ok(o1) && rt_vert_ok(o2))) o0 = o1 = o2 = float3(as_type<float>(0x7fc00000u));
#endif
  uint b = idx * 9u;
  ov[b + 0u] = o0.x; ov[b + 1u] = o0.y; ov[b + 2u] = o0.z;
  ov[b + 3u] = o1.x; ov[b + 4u] = o1.y; ov[b + 5u] = o1.z;
  ov[b + 6u] = o2.x; ov[b + 7u] = o2.y; ov[b + 8u] = o2.z;
  op[idx] = ptr;
}
inline void rt_emit_leaf_node(ulong blas_va, constant ulong *win, uint node_bound,
                              uint p, bool no_pair,
                              device float *ov, device uint *op, uint max_tris,
                              uint opq_cap, uint nonopq_cap,
                              threadgroup atomic_uint &tg_emitted,
                              threadgroup atomic_uint &tg_emitted_nonopq,
                              threadgroup atomic_uint &tg_err) {
  uint ntype = p & 7u;
  uint off = (p >> 3) << 6;
  if (off < 0x40u || (node_bound > 0u && off + 64u > node_bound) || !rt_g_valid(blas_va + ulong(off))) {
    atomic_fetch_max_explicit(&tg_err, 4u, memory_order_relaxed);
    return;
  }
  const device uint *node = (const device uint *)rt_g_host(blas_va + ulong(off), win);
  const device uint4 *p4 = (const device uint4 *)node;
  bool is_opq = (node[12] & 1u) != 0u;
  if (opq_cap > 0u && nonopq_cap == 0u && !is_opq) {
    atomic_fetch_max_explicit(&tg_err, 6u, memory_order_relaxed);
    return;
  }
  bool use_nonopq_bin = (opq_cap > 0u && nonopq_cap > 0u && !is_opq);
  uint bin_base = use_nonopq_bin ? opq_cap : 0u;
  uint bin_cap = (opq_cap == 0u) ? max_tris : (use_nonopq_bin ? nonopq_cap : opq_cap);
  uint idx0 = atomic_fetch_add_explicit(use_nonopq_bin ? &tg_emitted_nonopq : &tg_emitted, 1u, memory_order_relaxed);
  if (idx0 < bin_cap) {
    float3 o0, o1, o2;
    rt_decode_leaf_tri(p4, ntype, o0, o1, o2);
    rt_emit_tri(ov, op, bin_base + idx0, o0, o1, o2, (off >> 3) | ntype);
  }
  // M2: Expand paired tri 1 ONLY when ntype==0, L_PAIR (w12 & 0x80) is set, no sibling in the same box
  // explicitly references the same leaf unit, and tri 1's triangleId slot is either valid or synthetic 0.
  if (!no_pair && ntype == 0u && (node[12] & 0x80u)) {
    uint tid = node[15];
    uint p0 = (tid >> 8u) & 3u, p1 = (tid >> 10u) & 3u;
    bool t1_ok = (tid == 0u) || (p0 < 3u && p1 < 3u && p0 != p1);
    if (t1_ok) {
      uint idx1 = atomic_fetch_add_explicit(use_nonopq_bin ? &tg_emitted_nonopq : &tg_emitted, 1u, memory_order_relaxed);
      if (idx1 < bin_cap) {
        float3 o0, o1, o2;
        rt_decode_leaf_tri(p4, 1u, o0, o1, o2);
        rt_emit_tri(ov, op, bin_base + idx1, o0, o1, o2, (off >> 3) | 1u);
      }
    }
  }
}
// H3: Batched 64-thread-parallel GPU BVH4 extractor (1 threadgroup of 64 threads per BLAS).
// Tree-walk path uses 64-thread batched DFS over work[4096] + next_boxes[256] emitting leaf children directly;
// linear fallback path scans [leaf_off..end_off) across all 64 threads for k=0..3.
kernel void rt_extract_blas(constant RtExtractBlasArgs *jobs [[buffer(0)]],
                            uint tgid [[threadgroup_position_in_grid]],
                            uint lid [[thread_position_in_threadgroup]]) {
  const RtExtractBlasArgs a = jobs[tgid];
  threadgroup uint work[4096];
  threadgroup uint next_boxes[256];
  threadgroup atomic_uint tg_nbox;
  threadgroup atomic_uint tg_emitted;
  threadgroup atomic_uint tg_emitted_nonopq;
  threadgroup atomic_uint tg_err;
  threadgroup uint tg_s[7];       // [0]=sp, [1]=mode, [2]=node_bound, [3]=leaf_off, [4]=nleaves, [5]=fill_from_0, [6]=fill_from_1
  threadgroup ulong tg_sig[1];

  constant ulong *win = (constant ulong *)a.window_gpu;
  device float *ov = (device float *)a.out_verts_gpu;
  device uint *op = (device uint *)a.out_ptrs_gpu;
  if (!lid && a.stats) atomic_fetch_add_explicit((device atomic_uint *)a.stats + 3, 1u, memory_order_relaxed);
  if (lid == 0u) {
    atomic_store_explicit(&tg_emitted, 0u, memory_order_relaxed);
    atomic_store_explicit(&tg_emitted_nonopq, 0u, memory_order_relaxed);
    atomic_store_explicit(&tg_err, 0u, memory_order_relaxed);
    atomic_store_explicit(&tg_nbox, 0u, memory_order_relaxed);
    tg_s[0] = 0u; tg_s[1] = 0u; tg_s[2] = 0u;
    tg_s[3] = 0u; tg_s[4] = 0u; tg_s[5] = 0u; tg_s[6] = 0u;
    tg_sig[0] = 0ul;

    if (a.max_tris > 0u) {
      if (!rt_g_valid(a.blas_guest_va)) {
        atomic_store_explicit(&tg_err, 4u, memory_order_relaxed);
      } else {
        const device uint *hdr = (const device uint *)rt_g_host(a.blas_guest_va, win);
        uint h0  = hdr[0];
        uint h3  = hdr[3];
        uint h10 = hdr[10]; // +0x28: leaf section end
        uint h12 = hdr[12]; // +0x30: root node pointer
        uint h13 = hdr[13]; // +0x34: leaf/node section start
        uint h14 = hdr[14]; // +0x38: parent table offset
        tg_sig[0] = rt_blas_hdr_sig(h0, h3, h10, h12, h13);

        uint root = 0xffffffffu;
        bool use_tree = false;
        bool explicit_empty = false;
        if (rt_valid_node_ptr(a.hint_root)) {
          root = a.hint_root;
          use_tree = true;
        } else if (rt_valid_node_ptr(h12)) {
          root = h12;
          use_tree = true;
        } else if (a.hint_root == 0x3fffffffu || h12 == 0xffffffffu || h12 == 0x3fffffffu) {
          explicit_empty = true;
        }

        if (use_tree) {
          tg_s[2] = rt_compute_node_bound(h10, root, h13, h14);
          if ((root & 7u) <= 3u) {
            rt_emit_leaf_node(a.blas_guest_va, win, tg_s[2], root, false,
                              ov, op, a.max_tris, a.opq_cap, a.nonopq_cap,
                              tg_emitted, tg_emitted_nonopq, tg_err);
          } else {
            work[0] = root;
            tg_s[0] = 1u;
            tg_s[1] = 1u;
          }
        } else if (!explicit_empty) {
          if (h13 < 0x40u || (h13 & 63u) != 0u || h10 <= h13 || (h10 - h13) > 0x20000000u) {
            atomic_store_explicit(&tg_err, 4u, memory_order_relaxed);
          } else {
            tg_s[3] = h13;
            tg_s[4] = (h10 - h13) >> 6;
            tg_s[1] = 2u;
          }
        }
      }
    }
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);

  if (tg_s[1] == 1u) {
    uint max_iters = clamp((a.max_tris >> 3) + 2048u, 2048u, 131072u);
    uint iters = 0u;
    uint node_bound = tg_s[2];
    while (tg_s[0] > 0u && atomic_load_explicit(&tg_err, memory_order_relaxed) == 0u) {
      if (++iters > max_iters) {
        if (lid == 0u) atomic_fetch_max_explicit(&tg_err, 3u, memory_order_relaxed);
        threadgroup_barrier(mem_flags::mem_threadgroup);
        break;
      }
      uint cur_sp = tg_s[0];
      uint chunk = min(cur_sp, 64u);
      uint base = cur_sp - chunk;
      if (lid == 0u) atomic_store_explicit(&tg_nbox, 0u, memory_order_relaxed);
      threadgroup_barrier(mem_flags::mem_threadgroup);

      if (lid < chunk) {
        uint p = work[base + lid];
        if (p != 0xffffffffu && p != 0x3fffffffu) {
          uint ntype = p & 7u;
          uint off = (p >> 3) << 6;
          uint node_bytes = (ntype == 5u) ? 128u : 64u;
          if (ntype == 7u) {
            atomic_fetch_max_explicit(&tg_err, 5u, memory_order_relaxed);
          } else if (ntype == 4u || ntype == 5u) {
            if (off < 0x40u || (node_bound > 0u && off + node_bytes > node_bound) ||
                !rt_g_valid(a.blas_guest_va + ulong(off))) {
              atomic_fetch_max_explicit(&tg_err, 4u, memory_order_relaxed);
            } else {
              uint4 ch4 = *(const device uint4 *)rt_g_host(a.blas_guest_va + ulong(off), win);
              uint ch[4] = { ch4.x, ch4.y, ch4.z, ch4.w };
              for (int ci = 0; ci < 4; ci++) {
                uint c = ch[ci];
                if (c == 0xffffffffu || c == 0x3fffffffu) continue;
                uint ct = c & 7u;
                if (ct == 7u) {
                  atomic_fetch_max_explicit(&tg_err, 5u, memory_order_relaxed);
                } else if (ct <= 3u) {
                  bool has_sib = false;
                  for (int cj = 0; cj < 4; cj++) {
                    if (cj != ci && ch[cj] != 0xffffffffu && ch[cj] != 0x3fffffffu &&
                        (ch[cj] & 7u) <= 3u && (ch[cj] >> 3) == (c >> 3)) {
                      has_sib = true;
                      break;
                    }
                  }
                  rt_emit_leaf_node(a.blas_guest_va, win, node_bound, c, has_sib,
                                    ov, op, a.max_tris, a.opq_cap, a.nonopq_cap,
                                    tg_emitted, tg_emitted_nonopq, tg_err);
                } else if (ct == 4u || ct == 5u) {
                  uint bi = atomic_fetch_add_explicit(&tg_nbox, 1u, memory_order_relaxed);
                  if (bi < 256u) next_boxes[bi] = c;
                }
              }
            }
          }
        }
      }
      threadgroup_barrier(mem_flags::mem_threadgroup);

      uint nbox = atomic_load_explicit(&tg_nbox, memory_order_relaxed);
      if (nbox > 256u || base + nbox > 4096u) {
        if (lid == 0u) atomic_fetch_max_explicit(&tg_err, 2u, memory_order_relaxed);
      } else {
        for (uint j = lid; j < nbox; j += 64u) {
          work[base + j] = next_boxes[j];
        }
        if (lid == 0u) tg_s[0] = base + nbox;
      }
      threadgroup_barrier(mem_flags::mem_threadgroup);
    }
  } else if (tg_s[1] == 2u) {
    // M3: 64-thread parallel linear fallback scanning all k=0..3 slots with valid triangleId.
    uint leaf_off = tg_s[3];
    uint nleaves = tg_s[4];
    for (uint li = lid; li < nleaves; li += 64u) {
      uint off = leaf_off + (li << 6);
      ulong nva = a.blas_guest_va + ulong(off);
      if (!rt_g_valid(nva)) {
        atomic_fetch_max_explicit(&tg_err, 4u, memory_order_relaxed);
        break;
      }
      const device uint *node = (const device uint *)rt_g_host(nva, win);
      const device uint4 *p4 = (const device uint4 *)node;
      bool is_opq = (node[12] & 1u) != 0u;
      if (a.opq_cap > 0u && a.nonopq_cap == 0u && !is_opq) {
        atomic_fetch_max_explicit(&tg_err, 6u, memory_order_relaxed);
        break;
      }
      bool use_nonopq_bin = (a.opq_cap > 0u && a.nonopq_cap > 0u && !is_opq);
      uint bin_base = use_nonopq_bin ? a.opq_cap : 0u;
      uint bin_cap = (a.opq_cap == 0u) ? a.max_tris : (use_nonopq_bin ? a.nonopq_cap : a.opq_cap);
      uint tid = node[15];
      for (uint k = 0u; k < 4u; k++) {
        uint id = tid >> (8u * k);
        uint b0 = id & 3u, b1 = (id >> 2u) & 3u;
        if (b0 < 3u && b1 < 3u && b0 != b1) {
          uint idx = atomic_fetch_add_explicit(use_nonopq_bin ? &tg_emitted_nonopq : &tg_emitted, 1u, memory_order_relaxed);
          if (idx < bin_cap) {
            float3 o0, o1, o2;
            rt_decode_leaf_tri(p4, k, o0, o1, o2);
            rt_emit_tri(ov, op, bin_base + idx, o0, o1, o2, (off >> 3) | k);
          }
        }
      }
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
  }

  if (lid == 0u) {
    uint em0 = atomic_load_explicit(&tg_emitted, memory_order_relaxed);
    uint em1 = atomic_load_explicit(&tg_emitted_nonopq, memory_order_relaxed);
    uint em_total = em0 + em1;
    uint err = atomic_load_explicit(&tg_err, memory_order_relaxed);
    if (a.opq_cap > 0u && a.nonopq_cap > 0u) {
      if (err == 0u) {
        if (em_total > a.max_tris) err = 1u;
        else if (em0 > a.opq_cap || em1 > a.nonopq_cap) err = 6u;
      }
      tg_s[5] = min(em0, a.opq_cap);
      tg_s[6] = a.opq_cap + min(em1, a.nonopq_cap);
    } else {
      if (err == 0u && em0 > a.max_tris) err = 1u;
      tg_s[5] = min(em0, a.max_tris);
      tg_s[6] = a.max_tris;
    }
    if (a.out_cnt_gpu) *(device uint *)a.out_cnt_gpu = (err == 0u) ? a.max_tris : 0u;
    if (a.out_aux_gpu) {
      device RtBlasSlotAux *aux = (device RtBlasSlotAux *)a.out_aux_gpu;
      aux->hdr_sig = (err == 0u) ? tg_sig[0] : 0ul;
      aux->err_code = (err == 0u) ? 0u : ((err == 1u) ? em_total : (0x80000000u | err));
    }
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);
  if (a.max_tris == 0u) return;
  float qnan = as_type<float>(0x7fc00000u);
  if (a.opq_cap > 0u && a.nonopq_cap > 0u) {
    for (uint i = tg_s[5] + lid; i < a.opq_cap; i += 64u) {
      uint b = i * 9u;
      ov[b + 0u] = qnan; ov[b + 1u] = qnan; ov[b + 2u] = qnan;
      ov[b + 3u] = qnan; ov[b + 4u] = qnan; ov[b + 5u] = qnan;
      ov[b + 6u] = qnan; ov[b + 7u] = qnan; ov[b + 8u] = qnan;
      op[i] = 0u;
    }
    for (uint i = tg_s[6] + lid; i < a.max_tris; i += 64u) {
      uint b = i * 9u;
      ov[b + 0u] = qnan; ov[b + 1u] = qnan; ov[b + 2u] = qnan;
      ov[b + 3u] = qnan; ov[b + 4u] = qnan; ov[b + 5u] = qnan;
      ov[b + 6u] = qnan; ov[b + 7u] = qnan; ov[b + 8u] = qnan;
      op[i] = 0u;
    }
  } else {
    for (uint i = tg_s[5] + lid; i < a.max_tris; i += 64u) {
      uint b = i * 9u;
      ov[b + 0u] = qnan; ov[b + 1u] = qnan; ov[b + 2u] = qnan;
      ov[b + 3u] = qnan; ov[b + 4u] = qnan; ov[b + 5u] = qnan;
      ov[b + 6u] = qnan; ov[b + 7u] = qnan; ov[b + 8u] = qnan;
      op[i] = 0u;
    }
  }
}
)";
