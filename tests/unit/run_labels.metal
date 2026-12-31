// The job of test_run_labels_gpu.m: each thread turns one word of `src` into one word of `dst`, slowly if asked.
#include <metal_stdlib>
using namespace metal;
struct Env { ulong user, window, views; };
struct Job { ulong src, dst; uint add, spin; };
kernel void run_job(constant Env &env [[buffer(0)]], uint3 at [[thread_position_in_grid]]) {
  const device Job &k = *(const device Job *)env.user;
  const device ulong *window = (const device ulong *)env.window;
  const device uint *src = (const device uint *)(k.src + window[k.src >> 30]);
  device uint *dst = (device uint *)(k.dst + window[k.dst >> 30]);
  uint v = src[at.x], w = v | 1u;
  for (uint i = 0; i < k.spin; i++) w = w * 1664525u + 1013904223u;
  if (w == 0x12345u && k.spin == 0xFFFFFFFFu) v++;      // never; keeps the loop
  v = v * 31u + k.add;
  dst[at.x] = k.spin ? v + (w & 1u) * 2u : v;
}
