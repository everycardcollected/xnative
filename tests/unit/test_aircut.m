// test_aircut.m: src/gpuc/compile/aircut.h under the address sanitizer: a kernel whole and cut gives the same bits on the GPU; broken input never gets out of bounds.
// Pass the library built from tests/unit/aircut_ll.py.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include "aircut.h"
static int n, bad;
static void is(int ok, const char *what) { n++; if (!ok) { bad++; printf("FAIL %s\n", what); } }
enum { N = 4096 };
static int draw(id<MTLDevice> d, const uint8_t *b, size_t z, float *out) {
  NSError *e = nil; id<MTLLibrary> l = [d newLibraryWithData:dispatch_data_create(b, z, NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT) error:&e]; id<MTLFunction> f = [l newFunctionWithName:@"main0"];
  id<MTLComputePipelineState> p = f ? [d newComputePipelineStateWithFunction:f error:&e] : nil; if (!p) { printf("%s\n", e.localizedDescription.UTF8String); return 0; }
  id<MTLBuffer> v = [d newBufferWithLength:N * 4 options:MTLResourceStorageModeShared]; float *x = v.contents; for (int i = 0; i < N; i++) x[i] = (float)(i * 7 % 301) / 100.0f - 1.0f;
  id<MTLCommandBuffer> c = [[d newCommandQueue] commandBuffer]; id<MTLComputeCommandEncoder> k = [c computeCommandEncoder]; [k setComputePipelineState:p]; [k setBuffer:v offset:0 atIndex:0];
  [k dispatchThreads:MTLSizeMake(N, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)]; [k endEncoding]; [c commit]; [c waitUntilCompleted]; memcpy(out, x, N * 4); return c.status == MTLCommandBufferStatusCompleted;
}
int main(int argc, char **argv) { @autoreleasepool {
  if (argc != 2) return 2;
  NSData *f = [NSData dataWithContentsOfFile:@(argv[1])]; size_t z = f.length; uint32_t parts, ins; const char *why; uint8_t *b = malloc(z); memcpy(b, f.bytes, z);
  is(!airCut(&b, &z, 100000, &parts, &ins, &why) && z == f.length && !memcmp(b, f.bytes, z), "too small: left alone"); printf("instructions %u\n", ins);
  const int ok = airCut(&b, &z, 100, &parts, &ins, &why); is(ok && parts == 1u, why);
  Air *a = airRead(b, z); uint32_t fn = 0; if (a) for (uint32_t i = 0; i < a->top.nin; i++) if (a->top.in[i].id == AIR_B_MODULE) for (uint32_t k = 0; k < a->top.in[i].nin; k++) fn += a->top.in[i].in[k].kind == AIR_BLOCK && a->top.in[i].in[k].id == AIR_B_FUNC;
  is(fn == 2u, "two functions"); airFree(a);
  id<MTLDevice> d = MTLCreateSystemDefaultDevice(); static float x[N], y[N];
  is(draw(d, f.bytes, f.length, x), "the whole kernel runs"); is(draw(d, b, z, y), "the cut kernel runs"); is(!memcmp(x, y, sizeof x), "the same bits"); int all = 1; for (int i = 1; i < N; i++) all &= x[i] == x[0]; is(!all, "the kernel does something");
  uint32_t read = 0, cut = 0; const uint64_t at = airU64((const uint8_t *)f.bytes + 72), len = airU64((const uint8_t *)f.bytes + 80);
  for (uint32_t i = 0; i < 3000; i++) {   // one byte of the code changed, the hash made right again
    size_t q = f.length; uint8_t *c = malloc(q); memcpy(c, f.bytes, q); c[at + 28u + (i * 2654435761u) % (len - 28u)] ^= (uint8_t)(1u << (i % 8u)); uint8_t *h = memmem(c, q, "HASH\x20\0", 6); CC_SHA256(c + at, (CC_LONG)len, h + 6);
    Air *t = airRead(c, q); read += t != NULL; airFree(t); cut += (uint32_t)airCut(&c, &q, 100, &parts, &ins, &why); free(c);
  }
  printf("changed bytes: %u of 3000 still read as a tree, %u still cut\n", read, cut); is(read > 100u, "broken input got as far as the cut"); free(b);
  printf("test_aircut: %d checks, %d wrong: %s\n", n, bad, bad ? "FAIL" : "PASS"); return bad != 0;
} }
