// Looks at one level of a texture through a row, texel by texel, for test_way4_gpu.m.
#include <metal_stdlib>
using namespace metal;
struct Env { ulong user, window, views; };
struct Row { ulong read, write; uint word1, word3, levels, generation; };
struct Desc { ulong va, view, more; };                 // a row of the table that converted shaders read
struct Look {
  ulong out_va, ref, desc;                             // ref: resource ID of a 2D array with the expected content; desc: address of that table
  uint row, level, slice, ref_level, w, h;             // level: as the shader counts, from the row's first; w, h: that level's size
  uint arr, zero, channels, reps, pad0, pad1;          // zero: all 0. channels: the row shows r, g, r, 1. reps: how often, for long work
};
struct Seen { atomic_uint wrong, first; uint w, h, levels, pad[3]; };
kernel void way4_look(constant Env &env [[buffer(0)]], uint2 at [[thread_position_in_grid]]) {
  const device Look &k = *(const device Look *)env.user;
  const device ulong *window = (const device ulong *)env.window;
  device Seen &out = *(device Seen *)(k.out_va + window[k.out_va >> 30]);
  // The ID is taken out of the table as a texture, as the game's shaders do.
  const device char *entry = k.desc ? (const device char *)(k.desc + sizeof(Desc) * k.row + 8) : (const device char *)(env.views + sizeof(Row) * k.row);
  const device texture2d<float> &flat = *(const device texture2d<float> *)entry;
  const device texture2d_array<float> &many = *(const device texture2d_array<float> *)entry;
  const device texture2d_array<float> &ref = *(const device texture2d_array<float> *)&k.ref;
  if (at.x == 0 && at.y == 0) {
    out.w = k.arr ? many.get_width(k.level) : flat.get_width(k.level);
    out.h = k.arr ? many.get_height(k.level) : flat.get_height(k.level);
    out.levels = k.arr ? many.get_num_mip_levels() : flat.get_num_mip_levels();
  }
  if (at.x >= k.w || at.y >= k.h) return;
  uint wrong = 0;
  for (uint i = 0; i < k.reps; i++) {
    const uint2 p = (at + uint2(i * 61u, i * 37u)) % uint2(k.w, k.h);
    const float4 got = k.arr ? many.read(p, k.slice, k.level) : flat.read(p, k.level);
    float4 want = k.zero ? float4(0.0f) : ref.read(p, k.slice, k.ref_level);
    if (k.channels) want = float4(want.r, want.g, want.r, 1.0f);
    wrong += any(got != want) ? 1u : 0u;
  }
  if (wrong) {
    atomic_fetch_add_explicit(&out.wrong, wrong, memory_order_relaxed);
    atomic_fetch_min_explicit(&out.first, at.y << 16 | at.x, memory_order_relaxed);
  }
}
