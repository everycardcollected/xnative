// What every row of a list shows at this moment, for test_tm_frames.m. Each thread takes a row's texture out of the
// table anew, as a pixel of a draw does, and reads a texel of every level it shows. Every texel says which texture and level it is of.
#include <metal_stdlib>
using namespace metal;
struct Env { ulong user, window, views; };
struct Row { ulong read, write; uint word1, word3, levels, generation; };
struct Desc { ulong va, view, more; };                 // a row of the table that converted shaders read
struct Item { uint row, end, id, bc1; };               // end: the game's level behind the last one the row shows
struct Look { ulong items_va, out_va, msc; uint n, reps, seed, pad; };
struct Seen { atomic_uint reads, zero, wrong, finest, coarsest, sample, where, id, changed, pad[3]; };   // id: the first Metal texture seen; changed: reads that saw another one
// at: which item, and how often it was read before.
static void look_at(constant Env &env, uint2 at) {
  const device Look &k = *(const device Look *)env.user;
  if (at.x >= k.n || at.y >= k.reps) return;
  const device ulong *window = (const device ulong *)env.window;
  const Item it = ((const device Item *)(k.items_va + window[k.items_va >> 30]))[at.x];   // taken once: the game may overwrite it meanwhile
  device Seen &out = ((device Seen *)(k.out_va + window[k.out_va >> 30]))[at.x];
  if (it.row == 0) {                                   // the empty view, as the game's shaders take it: row 0 of the tables is no texture
    for (uint m = 0; m < it.end; m++) { atomic_fetch_add_explicit(&out.zero, 1, memory_order_relaxed); atomic_fetch_add_explicit(&out.reads, 1, memory_order_relaxed); }
    return;
  }
  const device char *entry = at.y & 1 ? (const device char *)(k.msc + sizeof(Desc) * it.row + 8) : (const device char *)(env.views + sizeof(Row) * it.row);
  const texture2d<float> t = *(const device texture2d<float> *)entry;
  const uint now = uint(*(const device ulong *)entry);
  uint before = 0;
  while (before == 0 && !atomic_compare_exchange_weak_explicit(&out.id, &before, now, memory_order_relaxed, memory_order_relaxed)) {}
  if (before != 0 && before != now) atomic_fetch_add_explicit(&out.changed, 1, memory_order_relaxed);
  const uint levels = t.get_num_mip_levels();
  const uint first = it.end - min(levels, it.end);
  atomic_fetch_min_explicit(&out.finest, first, memory_order_relaxed);
  atomic_fetch_max_explicit(&out.coarsest, first, memory_order_relaxed);
  uint r = ((at.y + 1) * 2654435761u) ^ (at.x * 40503u) ^ k.seed;
  for (uint m = 0; m < levels; m++) {
    r ^= r << 13; r ^= r >> 17; r ^= r << 5;
    const float4 c = t.read(uint2(r & 65535, r >> 16) % uint2(t.get_width(m), t.get_height(m)), m);
    // BC1: 5, 6 and 5 bits; BC7: 7 bits and a last one that is always set.
    const uint3 q = it.bc1 ? uint3(round(c.rgb * float3(31, 63, 31))) : uint3(round(c.rgb * 255.0f)) >> 1;
    const bool zero = all(c == 0.0f), wrong = !zero && (q.r != first + m + 1 || q.g != it.id || c.a != 1.0f);
    if (!zero && !wrong) continue;
    if (atomic_fetch_add_explicit(zero ? &out.zero : &out.wrong, 1, memory_order_relaxed) == 0) {
      atomic_store_explicit(&out.sample, q.r | q.g << 8 | q.b << 16 | uint(c.a * 255.0f) << 24, memory_order_relaxed);
      atomic_store_explicit(&out.where, (first + m) | levels << 8 | (at.y & 1) << 16 | (before != 0 && before != now ? 1u << 17 : 0u), memory_order_relaxed);
    }
  }
  atomic_fetch_add_explicit(&out.reads, levels, memory_order_relaxed);
}
// The same as a dispatch and as a draw. Each is a library of its own: a pipeline takes one with one function. The draw covers 1024 x 1024
// pixels once per instance and has no target, so no pixel hides another.
#if defined(TM_VERTEX) || defined(TM_FRAGMENT)
struct Out { float4 at [[position]]; uint copy [[flat, user(copy)]]; };
#endif
#if defined(TM_VERTEX)
vertex Out tm_frames_v(uint v [[vertex_id]], uint copy [[instance_id]]) { return Out{float4(v == 1 ? 3.0f : -1.0f, v == 2 ? 3.0f : -1.0f, 0.5f, 1.0f), copy}; }
#elif defined(TM_FRAGMENT)
fragment void tm_frames_f(constant Env &env [[buffer(0)]], Out in [[stage_in]]) {
  const device Look &k = *(const device Look *)env.user;
  const uint i = uint(in.at.x) + uint(in.at.y) * 1024u + in.copy * 1048576u;
  look_at(env, uint2(i % k.n, i / k.n));
}
#else
kernel void tm_frames(constant Env &env [[buffer(0)]], uint2 at [[thread_position_in_grid]]) { look_at(env, at); }
#endif
