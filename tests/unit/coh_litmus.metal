#include <metal_stdlib>
using namespace metal;

struct GpuEnv {
  ulong user, window, views;
};

struct ViewRow {
  ulong read, write;
  uint word1, word3, levels, generation;
};

struct LitmusArgs {
  ulong src_va;
  ulong dst_va;
  uint mode;     // 0=read_twin, 1=write_uav, 2=raw_read, 3=raw_write
  uint row;
  uint width;
  uint height;
  uint salt;
  uint flag;
};

static inline uint mix32(uint x) {
  x ^= x >> 16;
  x *= 0x7feb352du;
  x ^= x >> 15;
  x *= 0x846ca68bu;
  return x ^ (x >> 16);
}

static inline ulong xlate(ulong va, const device ulong *window) {
  va &= 0xfffffffffful;
  return va + window[va >> 30];
}

kernel void litmus_main(constant GpuEnv &env [[buffer(0)]], uint2 xy [[thread_position_in_grid]]) {
  const device LitmusArgs &a = *(const device LitmusArgs *)env.user;
  const device ulong *win = (const device ulong *)env.window;
  const device ViewRow *views = (const device ViewRow *)env.views;

  if (a.mode == 0u) {
    if (xy.x >= a.width || xy.y >= a.height) return;
    texture2d<float> rtex = *(const device texture2d<float> *)&views[a.row].read;
    constexpr sampler nearest(coord::pixel, address::clamp_to_edge, filter::nearest);
    uint4 rgba = uint4(round(rtex.sample(nearest, float2(xy * max(a.salt, 1u)) + 0.5f, level(0.0f)) * 255.0f));
    device uint *out = (device uint *)xlate(a.dst_va, win);
    out[xy.y * a.width + xy.x] = rgba.x | (rgba.y << 8) | (rgba.z << 16) | (rgba.w << 24);
  } else if (a.mode == 1u) {
    if (xy.x >= a.width || xy.y >= a.height) return;
    texture2d<float, access::write> wtex = *(const device texture2d<float, access::write> *)&views[a.row].write;
    uint v = a.flag == 1u ? a.salt : mix32(a.salt + xy.y * a.width + xy.x);
    float4 c = float4(float(v & 0xffu) / 255.0f, float((v >> 8) & 0xffu) / 255.0f,
                      float((v >> 16) & 0xffu) / 255.0f, float((v >> 24) & 0xffu) / 255.0f);
    wtex.write(c, xy);
    if (xy.x == 0u && xy.y == 0u && views[0].write != 0ul) {
      device atomic_uint *dirty = (device atomic_uint *)views[0].write;
      atomic_fetch_or_explicit(&dirty[a.row >> 5], 1u << (a.row & 31u), memory_order_relaxed);
    }
  } else if (a.mode == 2u) {
    uint idx = xy.y * a.width + xy.x;
    if (idx >= a.width * a.height) return;
    const device uint *src = (const device uint *)xlate(a.src_va, win);
    device uint *dst = (device uint *)xlate(a.dst_va, win);
    dst[idx] = src[idx];
  } else if (a.mode == 3u) {
    uint idx = xy.y * a.width + xy.x;
    if (idx >= a.width * a.height) return;
    device uint *dst = (device uint *)xlate(a.dst_va, win);
    dst[idx] = (a.flag == 1u) ? a.salt : mix32(a.salt + idx);
  }
}
