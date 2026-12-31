// For test_rt_spots_gpu.m. One ray at every object of the game's list: it must hit that object, 1 m away, under its number in the list,
// and the row and ID found with that number must be the object's. BY_PLACE 1 takes the place in the structure for the number.
#include <metal_stdlib>
using namespace metal;
using namespace metal::raytracing;
struct Env { ulong user, window, views, samplers; uint nviews, nsamplers; ulong fault; uint addr_hi[2]; ulong scenes; uint dispatch[3], tag, base[3], pad; };
struct Ask { ulong out, scene, list; uint count, number; };
struct Entry { ulong guest, scene, meta; uint count, flags; ulong generation, rows; };
struct Table { uint count, enabled; ulong hash, pad[2]; Entry e[64]; };
struct Meta { uint node, id_mask, flags, blas; ulong map, bases; uint split, count; ulong pad; };
struct Object { float row[12]; uint id_mask, flags; ulong shape; };
struct Out { uint number, ran; atomic_uint ghost, missed, far, id, row, first; };
kernel void main0(constant Env &env [[buffer(0)]], uint3 at [[thread_position_in_grid]], uint3 grid [[threads_per_grid]]) {
  if (!env.user || !env.window || !env.scenes) return;
  const device Ask &k = *(const device Ask *)env.user;
  const device ulong *win = (const device ulong *)env.window;
  device Out &o = *(device Out *)(k.out + win[k.out >> 30]);
  const uint i = at.y * grid.x + at.x;
  if (i >= k.count) return;
  const device Table &t = *(const device Table *)env.scenes;
  const device Entry *e = nullptr;
  for (uint n = 0; t.enabled && n < min(t.count, 64u); n++) if (t.e[n].guest == k.scene && (t.e[n].flags & 2u) && t.e[n].scene) e = &t.e[n];
  if (!e) return;
  if (i == 0) { o.number = k.number; o.ran = 1; }
  const device Object &g = ((const device Object *)(k.list + win[k.list >> 30]))[i];
  intersection_query<triangle_data, instancing> q;
  intersection_params p;
  p.force_opacity(forced_opacity::opaque);
  q.reset(ray(float3(g.row[3] + 0.5f, g.row[7] + 0.5f, g.row[11] - 1.0f), float3(0, 0, 1), 0, 1.5f), *(const device instance_acceleration_structure *)&e->scene, 0xff, p);
  q.next();
  const bool hit = q.get_committed_intersection_type() == intersection_type::triangle, on = (g.id_mask >> 24) != 0u && (g.flags & 0xffffffu) == 0u;   // the test marks what must not be hit
  uint bad = 0;
  if (hit && !on) { atomic_fetch_add_explicit(&o.ghost, 1u, memory_order_relaxed); bad = 1; }
  if (!hit && on) { atomic_fetch_add_explicit(&o.missed, 1u, memory_order_relaxed); bad = 1; }
  if (hit && on) {
    const uint n = BY_PLACE ? q.get_committed_instance_id() : q.get_committed_user_instance_id();
    if (abs(q.get_committed_distance() - 1.0f) > 0.01f) { atomic_fetch_add_explicit(&o.far, 1u, memory_order_relaxed); bad = 1; }
    if (n != i) { atomic_fetch_add_explicit(&o.id, 1u, memory_order_relaxed); bad = 1; }
    else {
      const device float *r = (const device float *)e->rows + 12u * n;
      if (((const device Meta *)e->meta)[n].id_mask != g.id_mask || r[3] != g.row[3] || r[7] != g.row[7]) { atomic_fetch_add_explicit(&o.row, 1u, memory_order_relaxed); bad = 1; }
    }
  }
  if (bad) atomic_store_explicit(&o.first, i, memory_order_relaxed);
}
