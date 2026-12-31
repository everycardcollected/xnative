// What a texture in a fixed slot shows, for test_no_storage_gpu.m. One function for each library: KIND 0 compute, 1 vertex, 2 pixel.
#include <metal_stdlib>
using namespace metal;
struct Env { ulong user, window, views; };
struct Slot { texture2d<float> read; ulong write; uint bytes, format, flags, generation; };   // NativeSlot
struct Look { uint desc_lo, want; ulong out_va; };                                          // want: 5, 6, 5 bits
struct Seen { atomic_uint right, zero, wrong, sample; };
#if KIND != 1
static void look(constant Env &env, constant Slot *slot, uint2 at) {
  const device Look &k = *(const device Look *)env.user;
  const device ulong *window = (const device ulong *)env.window;
  device Seen &out = *(device Seen *)(k.out_va + window[k.out_va >> 30]);
  const texture2d<float> t = slot[0].read;
  const float4 c = t.read((at * 2 + 1) * uint2(t.get_width(), t.get_height()) / 16);
  const uint3 q = uint3(round(c.rgb * float3(31, 63, 31)));
  const uint v = q.r << 11 | q.g << 5 | q.b;
  atomic_fetch_add_explicit(all(c == 0.0f) ? &out.zero : v == k.want && c.a == 1.0f ? &out.right : &out.wrong, 1, memory_order_relaxed);
  if (v != k.want) atomic_store_explicit(&out.sample, v | 1u << 31, memory_order_relaxed);
}
#endif
#if KIND == 0
kernel void no_storage_cs(constant Env &env [[buffer(0)]], constant Slot *slot [[buffer(1)]], uint2 at [[thread_position_in_grid]]) { look(env, slot, at); }
#elif KIND == 1
vertex float4 no_storage_vs(uint i [[vertex_id]]) { return float4(i == 1 ? 3.0f : -1.0f, i == 2 ? 3.0f : -1.0f, 0.5f, 1.0f); }
#else
fragment float4 no_storage_ps(float4 at [[position]], constant Env &env [[buffer(0)]], constant Slot *slot [[buffer(1)]]) { look(env, slot, uint2(at.xy)); return float4(1); }
#endif
