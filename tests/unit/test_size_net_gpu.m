// size_net (exec_size_net.inc): planted sizes over the limit become 0 and are counted, all other words stay as they were.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include "exec_kernels.inc"
enum { N = 700, LIMIT = 16384 };
static int run(id<MTLDevice> dev, id<MTLComputePipelineState> p, const uint32_t *in, uint32_t *out, uint32_t said[8], const uint32_t *rec) {
  id<MTLBuffer> a = [dev newBufferWithBytes:in length:(N + 1) * 32 options:MTLResourceStorageModeShared], s = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
  const uint32_t c[4] = {LIMIT, rec ? N - 100 : 0, 16, 256};
  id<MTLBuffer> rb = rec ? [dev newBufferWithBytes:rec length:N * 0x58c options:MTLResourceStorageModeShared] : a;
  id<MTLCommandBuffer> cb = [[dev newCommandQueue] commandBuffer]; id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
  [e setComputePipelineState:p]; [e setBuffer:a offset:0 atIndex:0]; [e setBytes:c length:16 atIndex:1]; [e setBuffer:s offset:64 atIndex:2]; [e setBuffer:rb offset:0 atIndex:3];
  [e dispatchThreads:MTLSizeMake(N, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)]; [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
  memcpy(out, a.contents, (N + 1) * 32); memcpy(said, (const uint8_t *)s.contents + 64, 32);
  return cb.error == nil;
}
int main(void) { @autoreleasepool {
  id<MTLDevice> dev = MTLCreateSystemDefaultDevice(); if (!dev) { printf("no GPU: NOT RUN\n"); return 2; }
  NSError *er = nil; id<MTLLibrary> l = [dev newLibraryWithSource:@(exec_kernels) options:nil error:&er]; if (!l) { NSLog(@"%@", er); return 1; }
  id<MTLComputePipelineState> p = [dev newComputePipelineStateWithFunction:[l newFunctionWithName:@"size_net"] error:&er]; if (!p) { NSLog(@"%@", er); return 1; }
  static uint32_t in[(N + 1) * 8], out[(N + 1) * 8], want[(N + 1) * 8]; uint32_t said[8]; int bad = 0;
  for (uint32_t i = 0; i < (N + 1) * 8; i++) in[i] = i % 8 ? 0xffffff00u + i % 8 : i * 7 % (LIMIT + 1);
  in[8 * 5] = LIMIT; in[8 * N] = ~0u;   // the limit itself is allowed; the row behind the last emitter isn't ours
  bad |= !run(dev, p, in, out, said, NULL) || memcmp(in, out, sizeof in) || said[0]; if (bad) printf("FAIL: sound sizes were touched, %u\n", said[0]);
  memcpy(want, in, sizeof in);
  const uint32_t at[4] = {0, 63, 64, N - 1}, v[4] = {LIMIT + 1, 1u << 24, 0x80000000u, ~0u};
  for (int i = 0; i < 4; i++) { in[8 * at[i]] = v[i]; want[8 * at[i]] = 0u; }
  int named = 0;
  if (!run(dev, p, in, out, said, NULL) || memcmp(want, out, sizeof want) || said[0] != 4u) { bad = 1; printf("FAIL: planted sizes, %u found\n", said[0]); }
  for (int i = 0; i < 4; i++) named |= said[1] == at[i] && said[2] == v[i];
  if (!named) { bad = 1; printf("FAIL: names emitter %u with %u\n", said[1], said[2]); }
  static uint32_t rec[N * 355]; memset(rec, 0, sizeof rec);   // the records: 16 and 256 are allowed, more isn't, behind the last record nothing is read
  for (uint32_t i = 0; i < N; i++) { in[8 * i] = 1 + i % 9; rec[355 * i + 136] = i % 17; rec[355 * i + 313] = i % 257; }
  in[8 * 40] = 0; rec[355 * 40 + 136] = 99; rec[355 * (N - 50) + 136] = 99; memcpy(want, in, sizeof in);
  if (!run(dev, p, in, out, said, rec) || memcmp(want, out, sizeof want) || said[0] || said[4]) { bad = 1; printf("FAIL: sound records, %u found\n", said[4]); }
  rec[355 * 7 + 136] = 17; rec[355 * 300 + 313] = 0x3f800000u; want[8 * 7] = want[8 * 300] = 0;
  if (!run(dev, p, in, out, said, rec) || memcmp(want, out, sizeof want) || said[0] || said[4] != 2u || !((said[5] == 7 && said[6] == 17) || (said[5] == 300 && said[7] == 0x3f800000u))) { bad = 1; printf("FAIL: planted records, %u found, emitter %u\n", said[4], said[5]); }
  puts(bad ? "test_size_net_gpu: FAILED" : "test_size_net_gpu: ok"); return bad;
} }
