// For test_bind_ahead_gpu.m. Reads its two buffers from the table that the bind made: 0 the number of the dispatch, 1 where the answer goes.
#include <metal_stdlib>
using namespace metal;
struct Entry { ulong va, texture, bytes; };
kernel void main0(const device Entry *res [[buffer(0)]]) {
  if (!res[0].va || !res[1].va || res[0].bytes != 4 || res[1].bytes != 4) return;
  *(device uint *)res[1].va = *(const device uint *)res[0].va ^ 0x5a5a5a5au;
}
