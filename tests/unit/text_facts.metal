// text_facts.metal: which of two versions of a compute shader played, for test_text_facts_gpu.m. KIND 1 stands for the version of today, 2 for the one made with facts.
#include <metal_stdlib>
using namespace metal;
struct Env { ulong user, window, views; };
kernel void main0(constant Env &env [[buffer(0)]], const device ulong *slots [[buffer(1)]], uint i [[thread_index_in_threadgroup]]) {
  const device uint *u = (const device uint *)env.user;
  const ulong out = ulong(u[8]) | ulong(u[9]) << 32;
  if (i == 0) *(device uint *)(out + ((const device ulong *)env.window)[out >> 30]) = KIND + (slots[0] ? 0 : 100);
}
