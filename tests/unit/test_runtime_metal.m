// test_runtime_metal.m: Metal text -> library bytes with the system alone (src/exec/xn_runtime_metal.m, airOnly in airlib.h): a compute, a mesh and a pixel function each come back as a library with
// exactly their function, which loads and makes a pipeline; the compute one also counts right. A broken text gives 0 and a reason. Uses the GPU for one tiny dispatch.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include "xn_runtime_metal.h"
#include "airlib.h"
static int n, bad;
static void is(int ok, const char *what) { n++; if (!ok) { bad++; printf("FAIL %s\n", what); } }
static id<MTLFunction> get(id<MTLDevice> d, const char *text, const char *what) {
  uint8_t *raw = NULL, *one; size_t z = 0, z1 = 0; char why[160] = "";
  if (!xnRuntimeMetal(text, strlen(text), 1, 0, &raw, &z, why)) { is(0, why); return nil; }
  one = airOnly(raw, z, "main0", &z1); free(raw); is(one != NULL, what); if (!one) return nil;
  NSError *e = nil; id<MTLLibrary> l = [d newLibraryWithData:dispatch_data_create(one, z1, NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT) error:&e]; free(one);
  is(l.functionNames.count == 1 && [l.functionNames[0] isEqual:@"main0"], what); return [l newFunctionWithName:@"main0"];
}
int main(void) { @autoreleasepool {
  id<MTLDevice> d = MTLCreateSystemDefaultDevice(); if (!d) { printf("no Metal device\n"); return 0; }
  static const char H[] = "#include <metal_stdlib>\nusing namespace metal;\n"; char t[2000]; NSError *e = nil;
  snprintf(t, sizeof t, "%skernel void main0(device uint *o [[buffer(0)]], uint i [[thread_position_in_grid]]) { o[i] = i * 3u + 1u; }\n", H);
  id<MTLFunction> f = get(d, t, "compute"); id<MTLComputePipelineState> c = f ? [d newComputePipelineStateWithFunction:f error:&e] : nil; is(c != nil, "compute pipeline");
  if (c) { id<MTLBuffer> b = [d newBufferWithLength:256 options:0]; id<MTLCommandBuffer> q = [[d newCommandQueue] commandBuffer]; id<MTLComputeCommandEncoder> x = [q computeCommandEncoder]; [x setComputePipelineState:c]; [x setBuffer:b offset:0 atIndex:0];
    [x dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)]; [x endEncoding]; [q commit]; [q waitUntilCompleted]; int ok = 1; for (uint32_t i = 0; i < 64; i++) ok &= ((uint32_t *)b.contents)[i] == i * 3u + 1u; is(ok, "the numbers"); }
  snprintf(t, sizeof t, "%sstruct In {\nfloat4 pos_ [[position]];\nfloat2 a0 [[user(a1), center_perspective]];\nfloat2 a2 [[user(a3), flat]];\nhalf4 a1l [[user(l1), center_perspective]];\n};\nstruct InUnpacked { float a; };\nstruct Out {\nfloat4 o0_ [[color(0)]];\n};\n"
    "[[fragment]] Out main0(In in_raw_ [[stage_in]]) { Out o; o.o0_ = float4(in_raw_.a0, in_raw_.a2) + float4(in_raw_.a1l); return o; }\n", H);
  f = get(d, t, "pixel"); is(f.functionType == MTLFunctionTypeFragment, "a pixel function");
  snprintf(t, sizeof t, "%sstruct V { float4 at [[position]]; };\n[[mesh]] void main0(mesh<V, void, 3, 1, topology::triangle> m, uint i [[thread_index_in_threadgroup]]) { if (!i) { m.set_primitive_count(1); for (uint k = 0; k < 3; k++) { V v; v.at = float4(k); m.set_vertex(k, v); m.set_index(k, k); } } }\n", H);
  f = get(d, t, "mesh"); is(f.functionType == MTLFunctionTypeMesh, "a mesh function");
  uint8_t *raw = NULL; size_t z = 0; char why[160] = ""; is(!xnRuntimeMetal("nonsense", 8, 1, 0, &raw, &z, why) && !raw && *why, "a broken text is refused, with a reason");
  printf("test_runtime_metal: %d checks, %d wrong: %s\n", n, bad, bad ? "FAIL" : "PASS"); return bad != 0;
} }
