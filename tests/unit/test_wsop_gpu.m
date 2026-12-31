// Which ops of a ticket wrote each row, on the GPU. One ticket, one slot for written pages, 8 ops (dispatches) in one Metal 4 command buffer, each
// with its own env (word 12 = the slot, word 13 = its ordinal + 1, as exec_metal's env() writes them). Only op 3 and op 6 write: op 3 marks R3 (1500
// rows), op 6 marks R6 (500 rows, 100 of them in R3). Every row is marked by many lanes of many SIMD groups at once (REPS dispatches x GROUPS x TG
// threads), so the op table's CAS claim and the fetch_or of the op bit race on the GPU, through the translator's helper (gpucRawpages g_rp_row). Then
// the CPU checks, as the drain would (xnRpRows, xnRpRowMasks): the rows are exactly R3 u R6; no row has two table entries (Metal's weak CAS must not
// split a row), and every key is one of the rows; masks: R3 only 1 << 3, R6 only 1 << 6, shared (1 << 3) | (1 << 6); a row may be all-ones only when
// the table's overflow word is nonzero, and that is reported; the drain leaves the slot clean. test_wsop_gpu: needs XN_GPU_LEASE_HELD=1, else rc 2.
// --neg: every env's ordinal word is 0: no row may come out exact ("A-WSOP --neg: caught", rc 1). --emit-msl F: writes the MSL to F and exits (CPU
// only). A watchdog (5 s) fails a command buffer that never completes. Exit: 0 pass, 1 fail (or --neg caught), 2 no lease / no Metal 4, 3 setup.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "xn_rawpages.h"

extern const char gpucPrelude[], gpucApprox[], gpucRawpages[];

enum { NOPS = 8, N3 = 1500, N6 = 500, SHARED = 100, REPS = 16, GROUPS = 256, TG = 256, WAIT_MS = 5000 };

static NSString *fixture_msl(void) {
  NSMutableString *s = [NSMutableString string];
  [s appendFormat:@"%s%s#define RP_HP false\n%s", gpucApprox, gpucPrelude, gpucRawpages];
  [s appendString:@"kernel void wsop_k(constant gpuEnv &env [[buffer(0)]], device const uint *rows [[buffer(1)]],\n"
                  @"                   constant uint &n [[buffer(2)]],\n"
                  @"                   uint tid [[thread_position_in_grid]], uint nthreads [[threads_per_grid]]) {\n"
                  @"  if (n == 0u) return;\n"
                  @"  for (uint k = tid; k < n * 64u; k += nthreads) g_rp_row(rows[k % n], env);\n"
                  @"}\n"];
  return s;
}

int main(int argc, char **argv) {
  @autoreleasepool {
    int neg = argc > 1 && !strcmp(argv[1], "--neg");
    if (argc > 2 && !strcmp(argv[1], "--emit-msl")) {
      NSString *m = fixture_msl();
      return [m writeToFile:[NSString stringWithUTF8String:argv[2]] atomically:YES encoding:NSUTF8StringEncoding error:nil] ? 0 : 3;
    }
    const char *lease = getenv("XN_GPU_LEASE_HELD");
    if (!lease || strcmp(lease, "1")) { fprintf(stderr, "test_wsop_gpu: refusing to open Metal without the GPU lease (XN_GPU_LEASE_HELD=1)\n"); return 2; }
    id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    if (!dev || ![dev supportsFamily:MTLGPUFamilyMetal4]) { fprintf(stderr, "no Metal 4 device\n"); return 2; }
    NSError *err = nil;
    MTLCompileOptions *co = [MTLCompileOptions new];
    co.languageVersion = MTLLanguageVersion4_0;
    id<MTLLibrary> lib = [dev newLibraryWithSource:fixture_msl() options:co error:&err];
    if (!lib) { fprintf(stderr, "compile: %s\n", err.localizedDescription.UTF8String); return 3; }
    id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"wsop_k"] error:&err];
    if (!pso) { fprintf(stderr, "pso: %s\n", err.localizedDescription.UTF8String); return 3; }
    // rows: R3 (1500) and R6 (500, its first 100 are R3's first 100)
    uint8_t *want = calloc(XN_RP_ROWS, 1);   // bit 0: R3, bit 1: R6
    static uint32_t r3[N3], r6[N6];
    uint32_t n3 = 0, n6 = 0;
    uint64_t x = 0x9e3779b97f4a7c15ull;
    while (n3 < N3 || n6 < N6) {
      x ^= x << 13; x ^= x >> 7; x ^= x << 17;
      const uint32_t r = (uint32_t)(x >> 20) % XN_RP_ROWS;
      if (want[r]) continue;
      if (n3 < N3) { r3[n3++] = r; want[r] = 1; }
      else { r6[n6++] = r; want[r] = 2; }
    }
    for (uint32_t k = 0; k < SHARED; k++) { want[r6[k]] = 0; r6[k] = r3[k]; want[r3[k]] = 3; }
    const MTLResourceOptions sh = MTLResourceStorageModeShared;
    id<MTLBuffer> slot = [dev newBufferWithLength:XN_RP_SLOT_BYTES options:sh];
    memset(slot.contents, 0, slot.length);
    id<MTLBuffer> b3 = [dev newBufferWithBytes:r3 length:sizeof r3 options:sh], b6 = [dev newBufferWithBytes:r6 length:sizeof r6 options:sh];
    id<MTLBuffer> envs[NOPS], ns[NOPS];
    NSMutableArray *all = [NSMutableArray arrayWithObjects:slot, b3, b6, nil];
    for (uint32_t k = 0; k < NOPS; k++) {
      envs[k] = [dev newBufferWithLength:112 options:sh];
      memset(envs[k].contents, 0, 112);
      ((uint64_t *)envs[k].contents)[12] = slot.gpuAddress;           // rawpages.c g_rp_slot: the ulong at byte 96
      ((uint64_t *)envs[k].contents)[13] = neg ? 0u : (uint64_t)k + 1u;  // The op's ordinal + 1 at byte 104
      const uint32_t n = k == 3 ? N3 : k == 6 ? N6 : 0u;
      ns[k] = [dev newBufferWithBytes:&n length:4 options:sh];
      [all addObject:envs[k]];
      [all addObject:ns[k]];
    }
    id<MTLResidencySet> rs = [dev newResidencySetWithDescriptor:[MTLResidencySetDescriptor new] error:&err];
    if (!rs) { fprintf(stderr, "residency set: %s\n", err.localizedDescription.UTF8String); return 3; }
    for (id<MTLBuffer> b in all) [rs addAllocation:b];
    [rs commit];
    [rs requestResidency];
    id<MTL4CommandQueue> q = [dev newMTL4CommandQueue];
    [q addResidencySet:rs];
    MTL4ArgumentTableDescriptor *td = [MTL4ArgumentTableDescriptor new];
    td.maxBufferBindCount = 3;
    id<MTL4ArgumentTable> at = [dev newArgumentTableWithDescriptor:td error:&err];
    id<MTL4CommandAllocator> al = [dev newCommandAllocator];
    id<MTL4CommandBuffer> cb = [dev newCommandBuffer];
    if (!q || !at || !al || !cb) { fprintf(stderr, "setup failed\n"); return 3; }
    [cb beginCommandBufferWithAllocator:al];
    id<MTL4ComputeCommandEncoder> e = [cb computeCommandEncoder];
    [e setComputePipelineState:pso];
    for (uint32_t k = 0; k < NOPS; k++) {   // op k: REPS dispatches with its env (the table's state is taken per dispatch)
      [at setAddress:envs[k].gpuAddress atIndex:0];
      [at setAddress:(k == 6 ? b6 : b3).gpuAddress atIndex:1];
      [at setAddress:ns[k].gpuAddress atIndex:2];
      [e setArgumentTable:at];
      for (int r = 0; r < REPS; r++) [e dispatchThreadgroups:MTLSizeMake(GROUPS, 1, 1) threadsPerThreadgroup:MTLSizeMake(TG, 1, 1)];
    }
    [e endEncoding];
    [cb endCommandBuffer];
    __block int done = 0, gerr = 0;
    MTL4CommitOptions *o = [MTL4CommitOptions new];
    [o addFeedbackHandler:^(id<MTL4CommitFeedback> f) {
      gerr = f.error != nil;
      if (f.error) fprintf(stderr, "GPU error: %s\n", f.error.localizedDescription.UTF8String);
      __atomic_store_n(&done, 1, __ATOMIC_RELEASE);
    }];
    const id<MTL4CommandBuffer> l[] = {cb};
    [q commit:l count:1 options:o];
    struct timespec t0, t;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (;;) {
      if (__atomic_load_n(&done, __ATOMIC_ACQUIRE)) break;
      clock_gettime(CLOCK_MONOTONIC, &t);
      if ((t.tv_sec - t0.tv_sec) * 1000 + (t.tv_nsec - t0.tv_nsec) / 1000000 > WAIT_MS) { fprintf(stderr, "watchdog: the command buffer never completed\n"); return 1; }
      usleep(1000);
    }
    if (gerr) return 1;
    uint32_t *s = slot.contents;
    // no row with two entries; every key a written row
    const uint32_t *tbl = s + XN_RP_OPT_AT;
    uint8_t *seen = calloc(XN_RP_ROWS, 1);
    uint32_t dup = 0, stray = 0, keys = 0;
    for (uint32_t i = 0; i < XN_RP_OPT; i++) {
      const uint32_t k = tbl[2u * i];
      if (!k) continue;
      keys++;
      if (k - 1u >= XN_RP_ROWS || !want[k - 1u]) { stray++; continue; }
      dup += seen[k - 1u]++ != 0;
    }
    const uint32_t ovf = tbl[2u * XN_RP_OPT];
    uint32_t *rows = malloc(XN_RP_ROWS * 4), *masks = malloc(XN_RP_ROWS * 4);
    const uint32_t n = xnRpRows(s, rows, XN_RP_ROWS, 0, NULL, NULL);
    uint32_t missing = 0, extra = 0, exact = 0, all1 = 0, wrong = 0;
    for (uint32_t i = 0; i < n; i++) extra += !want[rows[i]];
    for (uint32_t r = 0; r < XN_RP_ROWS; r++) if (want[r]) { uint32_t f = 0; for (uint32_t i = 0; i < n && !f; i++) f = rows[i] == r; missing += !f; }
    (void)xnRpRowMasks(s, rows, masks, n, 1, NULL);
    for (uint32_t i = 0; i < n; i++) {
      const uint8_t w = want[rows[i]];
      const uint32_t m = (w & 1 ? 1u << 3 : 0u) | (w & 2 ? 1u << 6 : 0u);
      if (masks[i] == m) exact++;
      else if (masks[i] == 0xffffffffu) all1++;
      else wrong++;
    }
    uint64_t cl = 0;
    (void)xnRpRows(s, rows, XN_RP_ROWS, 1, NULL, &cl);
    uint32_t dirty = 0;
    for (size_t k = 0; k < XN_RP_SLOT_WORDS; k++) dirty += s[k] != 0;
    printf("A-WSOP%s: %u rows (want %u), %u missing, %u extra; table %u keys, %u duplicate, %u stray, overflow %u; masks %u exact, %u all-ones, %u wrong; slot %u words left\n",
           neg ? " --neg" : "", n, N3 + N6 - SHARED, missing, extra, keys, dup, stray, ovf, exact, all1, wrong, dirty);
    if (neg) {
      const int caught = exact == 0;
      printf("A-WSOP --neg: %s\n", caught ? "caught (no ordinal: no row exact)" : "MISSED");
      return caught ? 1 : 0;
    }
    const int pass = !missing && !extra && !dup && !stray && !wrong && (all1 == 0 || ovf != 0) && !dirty && n == N3 + N6 - SHARED;
    printf("A-WSOP: %s\n", pass ? "PASS" : "FAIL");
    return pass ? 0 : 1;
  }
}
