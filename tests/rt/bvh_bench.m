// Metal 4 runner: node cases, full-image comparison against the C reference, throughput.
// Buffers are private copies made with newBufferWithBytes (never the no-copy variant).
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include "bvh_cases.h"

#define NR 2000000u
#define REPS 15
static id<MTLDevice> dev; static id<MTL4CommandQueue> queue; static id<MTLResidencySet> res;
static id<MTL4CommandAllocator> alloc; static id<MTL4ArgumentTable> table; static id<MTLLibrary> lib;

static id<MTLBuffer> buf(const void *p, size_t n) {
    id<MTLBuffer> b = p ? [dev newBufferWithBytes:p length:n options:0] : [dev newBufferWithLength:n options:0];
    if (!b) { printf("buffer allocation failed\n"); exit(2); }
    [res addAllocation:b]; [res commit]; [res requestResidency]; return b;
}
static id<MTLComputePipelineState> pipe_for(NSString *fn, uint32_t mode, uint32_t ring) {
    MTLFunctionConstantValues *v = [MTLFunctionConstantValues new]; NSError *e;
    [v setConstantValue:&mode type:MTLDataTypeUInt atIndex:0]; [v setConstantValue:&ring type:MTLDataTypeUInt atIndex:1];
    id<MTLFunction> f = [lib newFunctionWithName:fn constantValues:v error:&e];
    id<MTLComputePipelineState> p = f ? [dev newComputePipelineStateWithFunction:f error:&e] : nil;
    if (!p) { printf("pipeline: %s\n", e.localizedDescription.UTF8String); exit(2); }
    return p;
}
// One dispatch per command buffer; returns GPU milliseconds from the commit feedback.
static double run(id<MTLComputePipelineState> p, id<MTLBuffer> mem, id<MTLBuffer> rays, id<MTLBuffer> out, uint32_t tlas, uint32_t n) {
    uint32_t a[2] = { tlas, n }; static id<MTLBuffer> args; if (!args) args = buf(a, 8); memcpy(args.contents, a, 8);
    [table setAddress:mem.gpuAddress atIndex:0]; [table setAddress:rays.gpuAddress atIndex:1];
    [table setAddress:out.gpuAddress atIndex:2]; [table setAddress:args.gpuAddress atIndex:3];
    [alloc reset]; id<MTL4CommandBuffer> cb = [dev newCommandBuffer]; [cb beginCommandBufferWithAllocator:alloc];
    id<MTL4ComputeCommandEncoder> ce = [cb computeCommandEncoder];
    [ce setComputePipelineState:p]; [ce setArgumentTable:table];
    [ce dispatchThreads:MTLSizeMake(n, 1, 1) threadsPerThreadgroup:MTLSizeMake(MIN((NSUInteger)64, p.maxTotalThreadsPerThreadgroup), 1, 1)];
    [ce endEncoding]; [cb endCommandBuffer];
    __block double ms = -1; __block bool bad = false; dispatch_semaphore_t done = dispatch_semaphore_create(0);
    MTL4CommitOptions *opt = [MTL4CommitOptions new];
    [opt addFeedbackHandler:^(id<MTL4CommitFeedback> f) { ms = (f.GPUEndTime - f.GPUStartTime) * 1e3; bad = f.error != nil; dispatch_semaphore_signal(done); }];
    [queue commit:&cb count:1 options:opt]; dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
    if (bad) { printf("GPU error\n"); exit(2); }
    return ms;
}
static int cmpd(const void *a, const void *b) { double x = *(const double *)a, y = *(const double *)b; return (x > y) - (x < y); }
static void trace_cpu(const Scene *s, const Ray *r, Hit *h, int mode, uint32_t ring, uint32_t *restarts) {
    static _Atomic uint32_t total; total = 0;
    dispatch_apply(500, DISPATCH_APPLY_AUTO, ^(size_t k) { uint32_t c = 0;
        for (uint32_t i = (uint32_t)k * (NR / 500); i < (k + 1) * (NR / 500); i++) h[i] = ref_trace(s->w, s->tlas, &r[i], mode, ring, &c);
        total += c; });
    *restarts = total;
}
static uint32_t differ(const Hit *a, const Hit *b, uint32_t *tdiff) {
    uint32_t n = 0; *tdiff = 0; for (uint32_t i = 0; i < NR; i++) { n += memcmp(&a[i], &b[i], sizeof(Hit)) != 0; *tdiff += memcmp(&a[i].t, &b[i].t, 4) != 0; } return n;
}
int main(int argc, char **argv) { @autoreleasepool {
    bool neg = argc > 2 && !strcmp(argv[2], "--neg"); int fails = 0;
    if (argc < 2) { printf("usage: bvh_bench bvh.metallib [--neg]\n"); return 2; }
    dev = MTLCreateSystemDefaultDevice(); NSError *e;
    if (![dev supportsFamily:MTLGPUFamilyMetal4]) { printf("no Metal 4\n"); return 2; }
    queue = [dev newMTL4CommandQueue]; alloc = [dev newCommandAllocator];
    res = [dev newResidencySetWithDescriptor:[MTLResidencySetDescriptor new] error:&e]; [queue addResidencySet:res];
    MTL4ArgumentTableDescriptor *td = [MTL4ArgumentTableDescriptor new]; td.maxBufferBindCount = 4; table = [dev newArgumentTableWithDescriptor:td error:&e];
    lib = [dev newLibraryWithURL:[NSURL fileURLWithPath:@(argv[1])] error:&e];
    if (!res || !table || !lib) { printf("setup: %s\n", e.localizedDescription.UTF8String); return 2; }
    printf("device: %s\n", dev.name.UTF8String);

    static uint32_t cm[CASE_UNITS * 16]; Case c[64]; uint32_t nc = cases_build(cm, c); Ray cr[64];
    for (uint32_t i = 0; i < nc; i++) { Ray r = { .tmax = c[i].tmax, .mask = c[i].ptr, .cull = (int32_t)c[i].sort };
        memcpy(r.o, c[i].o, 12); memcpy(r.d, c[i].d, 12); memcpy(r.inv, c[i].inv, 12); cr[i] = r; }
    if (neg) { cm[(7 << 4) + 3] ^= 1u << 29; cr[0].inv[1] = asf(asu(cr[0].inv[1]) ^ 1u); }   // GPU-side only
    id<MTLBuffer> bcm = buf(cm, sizeof cm), bcr = buf(cr, sizeof cr), bco = buf(NULL, 64 * 16);
    if (neg) cases_build(cm, c);
    for (int mode = 0; mode < 2; mode++) {
        run(pipe_for(@"intersect_cases", (uint32_t)mode, 16), bcm, bcr, bco, 0, nc); const uint32_t *o = bco.contents;
        uint32_t wrong = 0, bits = 0;
        for (uint32_t i = 0; i < nc; i++) {
            IsectOut r = ref_intersect(cm, c[i].ptr, c[i].tmax, c[i].o, c[i].d, c[i].inv, c[i].sort, mode);
            bool w = case_hit(c[i].ptr, o + i * 4, c[i].tmax) != (mode ? c[i].hit_cons : c[i].hit_model), b = memcmp(r.w, o + i * 4, 16) != 0;
            if ((w || b) && !neg) printf("  case %s mode %d: verdict %s bits %s\n", c[i].name, mode, w ? "WRONG" : "ok", b ? "DIFFER" : "equal");
            wrong += w; bits += b;
        }
        printf("node cases, %s: %u run, %u wrong verdicts, %u bit differences vs C\n", mode ? "conservative" : "model", nc, wrong, bits); fails += (wrong || bits);
    }
    Scene s = scene_build(64, 8);
    printf("scene: %u instances x %u triangles, %zu bytes\n", s.ninst, scene_tri_count(&s), s.bytes);
    Ray *r = malloc(NR * sizeof(Ray)); Hit *h = malloc(NR * sizeof(Hit)); id<MTLBuffer> bm = buf(s.w, s.bytes), bo = buf(NULL, NR * sizeof(Hit));
    int detected = 0, expected = 0;
    for (int set = 0; set < 2; set++) {
        if (set) rays_incoherent(r, NR, 12345); else rays_coherent(r, NR, 2000);
        id<MTLBuffer> br = buf(r, NR * sizeof(Ray)); const char *sn = set ? "incoherent" : "coherent";
        if (neg) {
            uint32_t rs, t; trace_cpu(&s, r, h, MODE_CONSERVATIVE, 16, &rs);
            id<MTLComputePipelineState> p = pipe_for(@"trace_rays", 1, 16); uint32_t *w = bm.contents, *rw = br.contents, root = s.tlas / 4 + (s.w[s.tlas / 4 + H_ROOT] >> 3) * 16;
            run(p, bm, br, bo, s.tlas, NR); uint32_t clean = differ(h, bo.contents, &t);
            w[root + 4] ^= 1u << 31; run(p, bm, br, bo, s.tlas, NR); uint32_t node = differ(h, bo.contents, &t); w[root + 4] ^= 1u << 31;
            uint32_t pick = 0; while (pick < NR && h[pick].leaf == PTR_NONE) pick++;
            rw[(size_t)pick * 12 + 5] ^= 1u << 31; run(p, bm, br, bo, s.tlas, NR); uint32_t ray = differ(h, bo.contents, &t);
            printf("%s: clean diffs %u, node bit diffs %u, one ray bit diffs %u (ray %u)\n", sn, clean, node, ray, pick);
            expected += 2; detected += (node > 0) + (ray == 1); if (clean) { printf("baseline is not clean\n"); return 2; }
            continue;
        }
        struct { const char *n; uint32_t mode, ring; } cfg[] = { { "model", 0, 16 }, { "conservative", 1, 16 }, { "conservative", 1, 4 } };
        for (int k = 0; k < 3; k++) {
            uint32_t rs, td2; trace_cpu(&s, r, h, (int)cfg[k].mode, cfg[k].ring, &rs);
            uint64_t steps = 0, hits = 0; uint32_t mx = 0; for (uint32_t i = 0; i < NR; i++) { steps += h[i].steps; hits += h[i].leaf != PTR_NONE; if (h[i].steps > mx) mx = h[i].steps; }
            id<MTLComputePipelineState> p = pipe_for(@"trace_rays", cfg[k].mode, cfg[k].ring); double ms[REPS];
            for (int i = 0; i < REPS + 2; i++) { double q = run(p, bm, br, bo, s.tlas, NR); if (i >= 2) ms[i - 2] = q; }
            uint32_t d = differ(h, bo.contents, &td2); qsort(ms, REPS, sizeof *ms, cmpd); double med = ms[REPS / 2];
            printf("%-10s %-12s ring %-2u: median %.3f ms (min %.3f max %.3f) %.1f Mrays/s  hits %.1f%%  steps/ray %.1f max %u  restarts %u  diffs vs C %u (t %u)\n",
                   sn, cfg[k].n, cfg[k].ring, med, ms[0], ms[REPS - 1], NR / med / 1e3, 100.0 * hits / NR, (double)steps / NR, mx, rs, d, td2);
            fails += d != 0;
        }
    }
    if (neg) { // case mutations must have produced failures above (fails counts failing modes)
        expected += 1; detected += fails > 0; printf("%s: %d of %d GPU negative controls detected\n", detected == expected ? "PASS" : "FAIL", detected, expected); return detected != expected; }
    printf("%s\n", fails ? "FAIL" : "PASS"); return fails != 0;
} }
