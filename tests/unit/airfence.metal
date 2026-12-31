// airfence.metal: the pairs airfence.h looks for, and what it must leave alone (test_airfence.sh). fence(memory, order, reach) and bar(memory, reach) get their real names in the text of the library (test_airfence.sh).
#include <metal_stdlib>
using namespace metal;
extern "C" void xn_fence(uint, uint, uint);
extern "C" void xn_bar(uint, uint);
#define fence xn_fence
#define bar xn_bar
kernel void main0(device float *o [[buffer(0)]], uint i [[thread_position_in_grid]], uint n [[threads_per_grid]]) {
  o[i] = 1.5f; fence(7, 4, 3); bar(0, 1);                                        // a pair
  float a = o[(i + 1) % n]; fence(7, 4, 3); o[i + n] = a * 0.25f; bar(0, 1);     // work between the two: left alone
  if (a > 3.0f) { o[i] = a; fence(7, 4, 3); bar(0, 1); a += o[0]; }              // a pair in a branch
  bar(0, 1);                                                                     // a barrier alone
  o[i + 2 * n] = a; fence(7, 4, 3); bar(2, 1);                                   // the barrier orders something already: left alone
  a += o[(i + 5) % n]; fence(5, 4, 3); bar(0, 1);                                // another fence: left alone
  o[i + 3 * n] = a; fence(7, 4, 1); bar(0, 1);                                   // a fence of another reach: left alone
  o[i + 5 * n] = a; fence(7, 5, 3); bar(0, 1);                                   // of another order: left alone
  o[i + 6 * n] = a; fence(7, 4, 3); bar(0, 2);                                   // a barrier of another reach: left alone
  o[i + 4 * n] = a + 7.0f; fence(7, 4, 3); bar(0, 1);                            // a pair at the end
}
