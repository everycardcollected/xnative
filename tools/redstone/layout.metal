// layout.metal: which numbers of a 16x16 matrix one lane holds, as the hardware says; matrix_fast.h counts on row_of and col_of. test_redstone_gpu compares.
#include <metal_stdlib>
#include <metal_tensor>
#include <MetalPerformancePrimitives/MetalPerformancePrimitives.h>
using namespace metal;
using namespace mpp::tensor_ops;
template <typename W> static void look(device uint4 *out, device W *w, uint lane) {
  constexpr auto what = matmul2d_descriptor(16, 16, 16, false, true, false, matmul2d_descriptor::mode::multiply_accumulate);
  typedef tensor<device W, dextents<int, 2>, tensor_inline> Weights;
  matmul2d<what, execution_simdgroup> op;
  Weights right((typename Weights::data_handle_type)w, dextents<int, 2>(16, 16), array<int, 2>{1, 16});
  auto left = op.template get_left_input_cooperative_tensor<half, W, float>();
  auto to = op.template get_destination_cooperative_tensor<remove_addrspace_t<decltype(left)>, Weights, float>();
  for (ushort i = 0; i < 8; i++) { left[i] = 1; to[i] = 0; }
  op.run(left, right, to);
  for (ushort i = 0; i < 8; i++) {   // column, row
    auto a = left.get_multidimensional_index(i); auto b = to.get_multidimensional_index(i);
    out[lane * 8 + i] = uint4(a[0], a[1], b[0], b[1]);
  }
  out[256 + lane] = uint4(left.get_capacity(), to.get_capacity(), as_type<uint>(to[0]), 0);
}
kernel void redstone_layout(device uint4 *out [[buffer(0)]], device half *w [[buffer(1)]], uint lane [[thread_index_in_simdgroup]]) { look<half>(out, w, lane); look<metal_fp8_e4m3_format>(out + 288, (device metal_fp8_e4m3_format *)w, lane); }
