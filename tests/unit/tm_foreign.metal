// Reads every block of the texture that a row shows, for test_tm_foreign.m. A block carries 32 bits: the texture, the
// level and the block's number. Its first two texels give them back, in each of four formats.
#include <metal_stdlib>
using namespace metal;
struct Env { ulong user, window, views; };
struct Row { ulong read, write; uint word1, word3, levels, generation; };
struct Patch { uint level, x, y, w, h, id; };          // blocks that were copied from texture `id`
struct Item { uint row, end, id, kind; Patch patch; uint pad[2]; };
struct Look { ulong item_va, out_va; uint reps, pad; };
struct Bad { uint level, block, got, want; float4 a, b; };
struct Seen { atomic_uint blocks, zero, wrong, told, first, pad[3]; Bad bad[24]; };
static uint code(uint kind, float4 a, float4 b) {
  if (kind == 2) { const uint4 q = uint4(round(float4(a.rg, b.rg) * 255.0f)); return q.x | q.z << 8 | q.y << 16 | q.w << 24; }
  if (kind == 3) {
    const uint3 p = uint3(round(a.rgb * 255.0f)) >> 1, q = uint3(round(b.rgb * 255.0f)) >> 1;
    return (p.r | p.g << 7 | (p.b & 3) << 14) | (q.r | q.g << 7 | (q.b & 3) << 14) << 16;
  }
  const float3 f = float3(31, 63, 31);
  const uint3 p = uint3(round(a.rgb * f)), q = uint3(round(b.rgb * f));
  return (p.r << 11 | p.g << 5 | p.b) | (q.r << 11 | q.g << 5 | q.b) << 16;
}
kernel void tm_foreign(constant Env &env [[buffer(0)]], uint3 at [[thread_position_in_grid]]) {
  const device Look &k = *(const device Look *)env.user;
  const device ulong *window = (const device ulong *)env.window;
  const device Item &it = *(const device Item *)(k.item_va + window[k.item_va >> 30]);
  device Seen &out = *(device Seen *)(k.out_va + window[k.out_va >> 30]);
  const texture2d<float> t = *(const device texture2d<float> *)(env.views + sizeof(Row) * it.row);
  const uint levels = t.get_num_mip_levels(), first = it.end - min(levels, it.end);
  if (all(at == 0)) atomic_store_explicit(&out.first, first | levels << 8, memory_order_relaxed);
  uint i = at.x + at.y * 1024, m = 0, w = 0, h = 0;
  for (; m < levels; m++) {
    w = (t.get_width(m) + 3) / 4; h = (t.get_height(m) + 3) / 4;
    if (i < w * h) break;
    i -= w * h;
  }
  if (m == levels || t.get_width(m) < 2) return;
  const uint2 b = uint2(i % w, i / w);
  const float4 c0 = t.read(b * 4, m), c1 = t.read(b * 4 + uint2(1, 0), m);
  const uint level = first + m, got = code(it.kind, c0, c1);
  const bool copied = it.patch.id != 0 && level == it.patch.level && all(b >= uint2(it.patch.x, it.patch.y)) && all(b < uint2(it.patch.x + it.patch.w, it.patch.y + it.patch.h));
  const uint want = (copied ? it.patch.id : it.id) | level << 8 | i << 12;
  atomic_fetch_add_explicit(&out.blocks, 1, memory_order_relaxed);
  if (got == want) return;
  const bool zero = all(c0.rgb == 0.0f) && all(c1.rgb == 0.0f);
  atomic_fetch_add_explicit(zero ? &out.zero : &out.wrong, 1, memory_order_relaxed);
  const uint n = atomic_fetch_add_explicit(&out.told, 1, memory_order_relaxed);
  if (n >= 24) return;
  device Bad &x = out.bad[n];
  x.level = level; x.block = i; x.got = got; x.want = want; x.a = c0; x.b = c1;
}
