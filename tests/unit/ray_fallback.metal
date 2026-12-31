// For test_ray_fallback.m. VERSION 0 our own version of a ray shader, 1 the pack's, whose arguments sit in the same table.
// Ours finds its scene the way the translated shaders do (g_rt_lookup): the table's address in the block at buffer 0, then the guest address.
#include <metal_stdlib>
using namespace metal;
using namespace metal::raytracing;
struct Env { ulong user, window, views, samplers; uint nviews, nsamplers; ulong fault; uint addr_hi[2]; ulong scenes; uint dispatch[3], tag, base[3], pad; };
struct Ask { ulong out, scene; uint number, table, magic, at; };   // table: the scene stands there, at this byte; its upper half is that of scene
struct Entry { ulong guest, scene, meta; uint count, flags; ulong generation, pad; };
struct Table { uint count, enabled; ulong hash, pad[2]; Entry e[64]; };
struct Out { uint version, number; Env env; uint found, pad; float far[192]; };
kernel void main0(constant Env &env [[buffer(0)]], uint3 at [[thread_position_in_grid]], uint3 grid [[threads_per_grid]]) {
  if (VERSION || !env.user || !env.window) return;
  const device Ask &k = *(const device Ask *)env.user;
  if (k.magic != 0x72617973u) return;
  device Out &o = *(device Out *)(k.out + ((const device ulong *)env.window)[k.out >> 30]);
  const uint i = at.y * grid.x + at.x;
  ulong scene = k.scene;
  if (k.table) {
    const ulong where = (k.scene & 0xffffffff00000000ul | k.table) + k.at;
    scene = *(const device ulong *)(where + ((const device ulong *)env.window)[where >> 30]);
  }
  const device Entry *e = nullptr;
  if (env.scenes) {
    const device Table &t = *(const device Table *)env.scenes;
    for (uint n = 0; t.enabled && n < min(t.count, 64u); n++) if (t.e[n].guest == scene && (t.e[n].flags & 2u) && t.e[n].scene) e = &t.e[n];
  }
  if (i == 0) { o.version = VERSION; o.number = k.number; o.env = env; o.found = e != nullptr; }
  if (i >= 192) return;
  float far = 0;
  if (e) {
    intersection_query<triangle_data, instancing> q;
    intersection_params p;
    p.force_opacity(forced_opacity::opaque);
    q.reset(ray(float3(i % 16 + 0.5f, i / 16 + 0.5f, 0), float3(0, 0, 1), 0, 100), *(const device instance_acceleration_structure *)&e->scene, 0xff, p);
    q.next();
    if (q.get_committed_intersection_type() == intersection_type::triangle) far = q.get_committed_distance();
  }
  o.far[i] = far;
}
