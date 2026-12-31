// The stores of the native ray text whose format stands in a descriptor (rt.c gpucPutQ) against today's store (g_putD), byte by byte on the GPU: all 128 formats, random selectors, ranges, steps
// and addresses, edge values. How often g_putD itself differs from the plain g_put is counted beside it (snorm and unorm rounding) and is no fault of this form. Planted faults must fail the same comparison.
//   XN_GPU_LEASE_HELD=1 test_put_direct_gpu        about a second of GPU time
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include "compile/gpuc.h"
enum { CASES = 1 << 17, SLOT = 256, ROUNDS = 32 };
static NSString *const kKernel = @R"(
struct Arg { uint seed, n; };
static uint next(thread uint &s) { s ^= s << 13; s ^= s >> 17; s ^= s << 5; return s * 2654435761u; }
static constant uint kEdge[] = { 0u, 0x80000000u, 1u, 0x3f800000u, 0xbf800000u, 0x7f800000u, 0xff800000u, 0x7fc00000u, 0xffc00001u, 0x477fe000u, 0x477ff000u, 0x33000000u, 0x33000001u, 0x387fe000u, 255u, 256u, 65535u, 65536u, 0x7fffffffu, 0xffffffffu, 0x3f000000u, 0x437f0000u, 0x477fff00u, 0x00800000u };
kernel void put(constant gpuEnv &env [[buffer(0)]], constant Arg &a [[buffer(1)]], uint i [[thread_position_in_grid]]) {
  uint s = (i + 1u) * 2654435761u ^ a.seed * 0x9e3779b9u; if (s == 0u) s = 1u; next(s); next(s);
  uint format = i & 127u, sel = next(s) >> 20, r = next(s) >> 8; uint4 v;
  if (r & 1u) sel = (sel & ~7u) | 4u;
  if ((r & 6u) == 6u) sel = 0xfacu;
  for (uint k = 0u; k < 4u; k++) { uint x = next(s); v[k] = (x & 0x300u) == 0u ? next(s) : (x & 0x300u) == 0x100u ? as_type<uint>(float(int(next(s)) >> 8) / 4194304.0f) : (x & 0x300u) == 0x200u ? next(s) >> (x >> 27) : kEdge[(x >> 10) % 24u]; }
  Buf b; b.step = (r & 0x38u) == 0u ? 32u : 4u; b.room = (r & 0x40u) ? ~0u : (r >> 7 & 31u); b.first = (r >> 12 & 3u) == 0u;
  bool out = (r >> 14 & 15u) == 0u, fast = r >> 18 & 1u;   // out: an address outside the window
  ulong at = (ulong(out ? 3u : 512u) << 30) + ulong(i) * 256ul + 8ul + ((r >> 19 & 3u) == 0u ? next(s) >> 29 : (next(s) >> 30) * 4u);
  b.at = at;
  { Buf q = b; if (!g_in_aperture(q.at)) { q.room = 0u; q.first = false; } PUT_WAS(format, sel, v, q, env); }
  if (!out) b.at = at + (1ul << 30);
  ulong p = out ? 0ul : fast ? (b.at & 0xfffffffffful) + ((constant ulong *)env.window)[513] : g_host_put(b.at, env);
  PUT_NEW;
}
)";
static uint64_t run(id<MTLDevice> d, NSString *head, NSString *body, unsigned rounds, unsigned *first, bool plain) {
  MTLCompileOptions *o = [MTLCompileOptions new]; o.mathMode = MTLMathModeRelaxed; NSError *e = nil;
  id<MTLLibrary> l = [d newLibraryWithSource:[NSString stringWithFormat:@"%@%@#define PUT_WAS %s\n#define PUT_NEW %s\n%@", head, body, plain ? "g_put" : "g_putD", plain ? "g_putD(format, sel, v, b, env)" : "g_putQ(format, sel, v, b, p, env)", kKernel] options:o error:&e];
  id<MTLComputePipelineState> p = l ? [d newComputePipelineStateWithFunction:[l newFunctionWithName:@"put"] error:&e] : nil;
  if (!p) { fprintf(stderr, "%s\n", e.localizedDescription.UTF8String); exit(2); }
  id<MTLBuffer> A = [d newBufferWithLength:CASES * SLOT options:0], B = [d newBufferWithLength:CASES * SLOT options:0], W = [d newBufferWithLength:1024 * 8 options:0], E = [d newBufferWithLength:512 options:0];
  uint64_t *w = W.contents; w[512] = A.gpuAddress - (512ull << 30); w[513] = B.gpuAddress - (513ull << 30);
  ((uint64_t *)E.contents)[1] = W.gpuAddress;   // gpuEnv.window
  id<MTLCommandQueue> q = [d newCommandQueue]; uint64_t bad = 0;
  for (unsigned r = 0; r < rounds; r++) {
    memset(A.contents, 0xa5, CASES * SLOT); memset(B.contents, 0xa5, CASES * SLOT);
    id<MTLCommandBuffer> c = [q commandBuffer]; id<MTLComputeCommandEncoder> x = [c computeCommandEncoder]; uint32_t arg[2] = { r + 1u, 0 };
    [x setComputePipelineState:p]; [x setBuffer:E offset:0 atIndex:0]; [x setBytes:arg length:8 atIndex:1]; [x useResource:A usage:MTLResourceUsageWrite]; [x useResource:B usage:MTLResourceUsageWrite]; [x useResource:W usage:MTLResourceUsageRead];
    [x dispatchThreads:MTLSizeMake(CASES, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)]; [x endEncoding]; [c commit]; [c waitUntilCompleted];
    if (c.status != MTLCommandBufferStatusCompleted) { fprintf(stderr, "GPU: %s\n", c.error.localizedDescription.UTF8String); exit(2); }
    for (unsigned i = 0; i < CASES; i++) if (memcmp((char *)A.contents + i * SLOT, (char *)B.contents + i * SLOT, SLOT)) {
      if (!bad++) *first = i & 127u;
      if (getenv("XN_PUT_LIST") && bad <= 8) { uint64_t a, b; memcpy(&a, (char *)A.contents + i * SLOT + 8, 8); memcpy(&b, (char *)B.contents + i * SLOT + 8, 8); printf("  round %u case %u format %u: %016llx %016llx\n", r, i, i & 127u, a, b); }
    }
    if (!r) { unsigned wrote = 0; for (unsigned i = 0; i < CASES; i++) for (unsigned k = 0; k < SLOT; k++) if (((uint8_t *)A.contents)[i * SLOT + k] != 0xa5) { wrote++; break; } if (wrote < CASES / 8) { fprintf(stderr, "only %u cases write\n", wrote); exit(2); } }
  }
  return bad;
}
int main(int argc, char **argv) {
  const int print = argc > 1 && !strcmp(argv[1], "--text");   // the Metal text alone, no GPU
  if (!print && !getenv("XN_GPU_LEASE_HELD")) { puts("put_direct: needs the GPU (XN_GPU_LEASE_HELD=1)"); return 77; }
  @autoreleasepool {
    unsigned f = 0; C *c = calloc(1, sizeof *c); c->putDirect = 0; Text t = {0}; rtQuickPut(c, &t);
    NSString *head = [NSString stringWithFormat:@"#define G_IS_FIRST simd_is_first()\n#define XN_AI __attribute__((always_inline))\n%s%s\n#define SLOAD_PTR const device uint *\n#define SLOAD_UPTR const device uint *\n#define SLOAD_ATTR inline\n#define BUF_ATTR inline\n#define BLOAD_ATTR inline\n#define BSTORE_ATTR inline\n%s\n#define FMT_ATTR inline\n#define FMT_WATTR inline\n%.*s", gpucApprox, gpucPrelude, gpucMemory, (int)t.n, t.p];
    NSString *text = @(gpucPutQ);
    if (print) { printf("%s%s#define PUT_WAS %s\n#define PUT_NEW %s\n%s", head.UTF8String, text.UTF8String, argc > 2 ? "g_put" : "g_putD", argc > 2 ? "g_putD(format, sel, v, b, env)" : "g_putQ(format, sel, v, b, p, env)", kKernel.UTF8String); return 0; }
    id<MTLDevice> d = MTLCreateSystemDefaultDevice(); uint64_t bad = run(d, head, text, ROUNDS, &f, false);
    printf("put_direct: %u cases, %llu different%s\n", CASES * ROUNDS, bad, bad ? [NSString stringWithFormat:@" (first: format %u)", f].UTF8String : "");
    unsigned g = 0; uint64_t old = run(d, head, text, ROUNDS, &g, true);
    printf("put_direct: today's g_putD against the plain g_put, for information: %llu different%s\n", old, old ? [NSString stringWithFormat:@" (first: format %u)", g].UTF8String : "");
    if (bad) return 1;
    // Omit the word alignment fault because the GPU already ignores the address's two low bits.
    static const char *const fault[][2] = {
      {"(sel & 7u) != 4u ? 0u : ", ""}, {"format - 20u < 3u", "format - 20u < 4u"}, {"format - 20u < 3u", "format - 19u < 4u"}, {"format == 11u || format == 13u ? 2u", "format == 11u || format == 12u || format == 13u ? 2u"},
      {"format == 5u ? 1u", "format == 6u ? 1u"}, {"format == 5u ? 1u", "format - 5u < 2u ? 1u"}, {"b.first || ", ""}, {"n <= b.room", "true"}, {"n <= b.room", "n < b.room"}, {"p & ~1ul", "p & ~3ul"},
      {"min(v.x, 65535u)", "v.x"}, {"min(v.x, 255u)", "v.x"}, {"ushort(min(v.x, 65535u))", "ushort(min(v.y, 65535u))"}, {"= v.x;", "= v.y;"}, {"format == 13u ? as_type", "format != 13u ? as_type"}, {"  g_putR(format | sel << 7, v, b.at, b.room, b.step | uint(b.first), w);\n}\n", "}\n"}, {"b.step = sf & ~1u", "b.step = 4u"}, {"b.first = sf & 1u", "b.first = false"}, {"sel << 7", "sel << 8"}, {"b.room = room", "b.room = ~0u"},
    };
    unsigned seen = 0, all = sizeof fault / sizeof *fault;
    for (unsigned i = 0; i < all; i++) {
      NSString *s = [text stringByReplacingOccurrencesOfString:@(fault[i][0]) withString:@(fault[i][1])]; if ([s isEqual:text]) { printf("fault %u not planted\n", i); continue; }
      if (run(d, head, s, 2, &f, false)) seen++; else printf("put_direct --neg: not noticed: %s -> %s\n", fault[i][0], fault[i][1]);
    }
    printf("put_direct --neg: %u/%u planted faults noticed\n", seen, all); return seen != all;
  }
}
