// Which way round does CS_RaytraceShadows_Mixed (61b8195a0e2fad8d) set bit 0x8000 of a reflection record? The original sets it when the shadow ray
// HITS and writes nothing on a miss. The readers (CS_RaytracingResolve 9ac39df1d2f63612 at 0xc660 and 2bd62d0f84eb75df at 0xa42c) take the sun away
// where it is set. Expected words come from the original, never from the pack. One pixel, one ray, outside all shadow maps. Runs our version,
// translated here with the game's options, and, if given, the pack's. Under the GPU lock, with an XNATIVE_CACHE_DIR of its own:
// build/test_ray_shadow_bit_gpu 61b8195a0e2fad8d.c.bin [PACK.metallib] Exit: 0 ours right and the planted fault caught, 1 not, 77 no ray tracing. A
// wrong pack is printed and does not change the exit code.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <math.h>
#include "gpu.h"
#include "shader.h"
void shaderBuildGpuOptions(const ShaderCompileOpts *opts, gpuOptions *gopt);   // src/gpuc/shader_bridge.c

#define GUEST 0x8000000000ull   // window band 512, the first one a shader may write
enum { SIZE = 1 << 20, BAND = 512,
       ROOT = 0x2000, VIEW = 0x3000 + 32 * 4, TABLE = 0x4000, LIGHT = 0x5000, TILES = 0x6000, PIXELS = 0x7000, CAMERA = 0x8000,
       CASCADES = 0x9000, RECORDS = 0xa000, BLOCKER = 0x40000, BEHIND = 0x50000, ABSENT = 0x60000 };
enum { W = 8, H = 4, PX = 3, PY = 2, AT = 3 * (PY * W + PX), RECORD_WORDS = 3 * W * H };
static const uint32_t kIn = 0x28053C00, kSet = 0x2805BC00;   // distance 1.0 in the low half

typedef struct { uint64_t user, window, views, samplers; uint32_t nviews, nsamplers; uint64_t fault; uint32_t addr_hi[2]; uint64_t scratch;
                 uint32_t dispatch[3], tag, group_base[3], pad1; } Env;
typedef struct { uint64_t read, write; uint32_t word1, word3, levels, generation; } ViewRow;
typedef struct { uint32_t node, word0, word1, base; uint64_t prims, geoms; uint32_t geom_count, tris; uint64_t pad; } InstMeta;
typedef struct { uint64_t key; MTLResourceID as; uint64_t meta; uint32_t count, flags; uint64_t generation, pad; } SceneRow;
typedef struct { uint32_t count, enabled; uint64_t hash, pad0, pad1; SceneRow row[64]; } SceneTable;
typedef struct { uint64_t ptr; MTLResourceID tex; uint64_t meta; } PackEntry;
typedef struct { uint64_t cb, pad[5], win, table; } PackRoot;
_Static_assert(sizeof(Env) == 96 && sizeof(ViewRow) == 32 && sizeof(InstMeta) == 48 && sizeof(SceneTable) == 3104, "layout");
_Static_assert(sizeof(PackEntry) == 24 && sizeof(PackRoot) == 64, "layout");

typedef struct { const char *name; uint32_t two, first, second, want; } Case;
static const Case kCases[] = {
  {"hit", 0, ABSENT, BLOCKER, kSet},
  {"miss", 0, ABSENT, BEHIND, kIn},
  {"hit only in the second scene", 1, BEHIND, BLOCKER, kSet},
  {"hit only in the first scene", 1, BLOCKER, BEHIND, kSet},
  {"miss in both scenes", 1, BEHIND, BEHIND, kIn},
  {"scene missing", 0, ABSENT, ABSENT, kIn},
};
enum { CASES = sizeof kCases / sizeof *kCases };

static id<MTLDevice> dev;
static id<MTLCommandQueue> queue;
static id<MTLResidencySet> live;
static id<MTLBuffer> guest, window, views, table, env_buf, cb_buf, heap, root_buf;

static id<MTLBuffer> buffer(NSUInteger n) {
  id<MTLBuffer> b = [dev newBufferWithLength:n options:MTLResourceStorageModeShared];
  memset(b.contents, 0, n); [live addAllocation:b];
  return b;
}
static uint32_t *at(uint32_t off) { return (uint32_t *)((char *)guest.contents + off); }
static void put(uint32_t off, uint32_t dword, float v) { memcpy(at(off) + dword, &v, 4); }

static id<MTLTexture> texture(MTLPixelFormat f, uint32_t fill) {
  MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f width:W height:H mipmapped:NO];
  d.storageMode = MTLStorageModeShared;
  id<MTLTexture> t = [dev newTextureWithDescriptor:d]; [live addAllocation:t];
  uint32_t v[W * H]; for (int i = 0; i < W * H; i++) v[i] = fill;
  [t replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0 withBytes:v bytesPerRow:4 * W];
  return t;
}

static id<MTLAccelerationStructure> build(id<MTLCommandBuffer> cb, MTLAccelerationStructureDescriptor *d) {
  const MTLAccelerationStructureSizes z = [dev accelerationStructureSizesWithDescriptor:d];
  id<MTLAccelerationStructure> as = [dev newAccelerationStructureWithSize:z.accelerationStructureSize];
  id<MTLBuffer> scratch = [dev newBufferWithLength:MAX(z.buildScratchBufferSize, 16) options:MTLResourceStorageModePrivate];
  id<MTLAccelerationStructureCommandEncoder> e = [cb accelerationStructureCommandEncoder];
  [e buildAccelerationStructure:as descriptor:d scratchBuffer:scratch scratchBufferOffset:0]; [e endEncoding];
  [live addAllocation:as];
  return as;
}

// One square of 4 by 4 at p, across the ray.
static void scene(int row, uint32_t va, const double p[3], const double u[3], const double v[3]) {
  static const int c[6][2] = {{-1, -1}, {1, -1}, {1, 1}, {-1, -1}, {1, 1}, {-1, 1}};
  float xyz[18];
  for (int i = 0; i < 6; i++) for (int k = 0; k < 3; k++) xyz[3*i+k] = (float)(p[k] + 2 * c[i][0] * u[k] + 2 * c[i][1] * v[k]);
  MTLAccelerationStructureTriangleGeometryDescriptor *g = [MTLAccelerationStructureTriangleGeometryDescriptor descriptor];
  g.vertexBuffer = [dev newBufferWithBytes:xyz length:sizeof xyz options:MTLResourceStorageModeShared]; g.vertexStride = 12; g.triangleCount = 2;
  MTLPrimitiveAccelerationStructureDescriptor *pd = [MTLPrimitiveAccelerationStructureDescriptor descriptor]; pd.geometryDescriptors = @[g];
  id<MTLCommandBuffer> cb = [queue commandBuffer];
  id<MTLAccelerationStructure> low = build(cb, pd);
  MTLAccelerationStructureInstanceDescriptor in = {0};
  for (int k = 0; k < 3; k++) in.transformationMatrix.columns[k].elements[k] = 1;
  in.mask = 0xff; in.options = MTLAccelerationStructureInstanceOptionDisableTriangleCulling;
  MTLInstanceAccelerationStructureDescriptor *td = [MTLInstanceAccelerationStructureDescriptor descriptor];
  td.instancedAccelerationStructures = @[low]; td.instanceCount = 1;
  td.instanceDescriptorBuffer = [dev newBufferWithBytes:&in length:sizeof in options:MTLResourceStorageModeShared];
  id<MTLAccelerationStructure> top = build(cb, td);
  [cb commit]; [cb waitUntilCompleted];
  if (cb.status != MTLCommandBufferStatusCompleted) { NSLog(@"scene: %@", cb.error); exit(1); }
  id<MTLBuffer> meta = buffer(sizeof(InstMeta) + 8);
  uint32_t *prims = (uint32_t *)((char *)meta.contents + sizeof(InstMeta)); prims[0] = 0x80000000u; prims[1] = 0x80000001u;
  *(InstMeta *)meta.contents = (InstMeta){.node = ~0u, .word1 = 1u << 24 /* no culling */, .prims = meta.gpuAddress + sizeof(InstMeta), .geom_count = 2, .tris = 2};
  SceneTable *t = table.contents;
  t->row[row] = (SceneRow){.key = GUEST + va, .as = top.gpuResourceID, .meta = meta.gpuAddress, .count = 1, .flags = 3, .generation = 1};
}

static void raw(uint32_t slot, uint32_t to, uint32_t bytes) {
  const uint32_t d[4] = {(uint32_t)(GUEST + to), (uint32_t)(GUEST >> 32), bytes, 0xfacu | 20u << 12 | 3u << 28}; memcpy(at(slot), d, 16);
}
static void typed(uint32_t slot, uint32_t to, uint32_t count) {
  const uint32_t d[4] = {(uint32_t)(GUEST + to), (uint32_t)(GUEST >> 32) | 4u << 16, count, 0xfacu | 20u << 12}; memcpy(at(slot), d, 16);
}
static void image(uint32_t slot, uint32_t row, uint32_t format) {
  const uint32_t d[8] = {0x54230001u, format << 20, 0, 0, row, 1, ~row, 0}; memcpy(at(slot), d, 32);
}

static void setup(void) {
  guest = buffer(SIZE); window = buffer(8 * 1024); views = buffer(3 * sizeof(ViewRow)); table = buffer(sizeof(SceneTable));
  env_buf = buffer(sizeof(Env)); cb_buf = buffer(4 * 1024); heap = buffer(16 * sizeof(PackEntry)); root_buf = buffer(sizeof(PackRoot));
  uint64_t *win = window.contents; win[0] = guest.gpuAddress + 0x70000; win[BAND] = guest.gpuAddress - GUEST;
  // normal (0, 0, 1) with the marks a reflecting pixel needs; depth 100
  id<MTLTexture> normal = texture(MTLPixelFormatR32Uint, 0x88000000u | 2047u | 2047u << 12);
  const float far = 100; uint32_t bits; memcpy(&bits, &far, 4);
  id<MTLTexture> depth = texture(MTLPixelFormatR32Float, bits);
  ViewRow *v = views.contents;
  v[1].generation = v[2].generation = 1; v[1].word1 = 20u << 20; v[2].word1 = 22u << 20; v[1].levels = v[2].levels = 1;
  MTLResourceID n_id = normal.gpuResourceID, d_id = depth.gpuResourceID; memcpy(&v[1].read, &n_id, 8); memcpy(&v[2].read, &d_id, 8);

  raw(ROOT + 4128, VIEW, 1024); raw(TABLE, LIGHT, 512); typed(TABLE + 64, TILES, 1); typed(TABLE + 96, PIXELS, 1);
  raw(TABLE + 160, CAMERA, 256); image(TABLE + 192, 1, 20); image(TABLE + 224, 2, 22); typed(TABLE + 256, RECORDS, RECORD_WORDS);
  raw(TABLE + 288, CASCADES, 1024);
  *at(TILES) = 1u << 27; *at(PIXELS) = PX | PY << 16;
  put(VIEW, 0, W); put(VIEW, 1, H); put(VIEW, 12, W); put(VIEW, 13, H);   // same size: no jitter
  put(CAMERA, 12, -1); put(CAMERA, 19, 1.0f / W); put(CAMERA, 20, 1.0f / H);   // looks along -z
  // The view ray ends at (0, 0, -100) and is thrown back along +z; the shadow ray starts one unit from there and goes against the light.
  const double o[3] = {0, 0, -99}, len = sqrt(0.09 + 0.64 + 0.25), dir[3] = {0.3 / len, 0.8 / len, -0.5 / len};
  const double ul = hypot(dir[1], dir[0]), u[3] = {dir[1] / ul, -dir[0] / ul, 0};
  const double w[3] = {dir[1]*u[2] - dir[2]*u[1], dir[2]*u[0] - dir[0]*u[2], dir[0]*u[1] - dir[1]*u[0]};
  double front[3], back[3];
  for (int k = 0; k < 3; k++) { put(LIGHT, 68 + k, (float)-dir[k]); front[k] = o[k] + 10 * dir[k]; back[k] = o[k] - 10 * dir[k]; }
  SceneTable *t = table.contents; t->count = 2; t->enabled = 1;
  scene(0, BLOCKER, front, u, w); scene(1, BEHIND, back, u, w);

  *(Env *)env_buf.contents = (Env){.user = cb_buf.gpuAddress, .window = window.gpuAddress, .views = views.gpuAddress, .nviews = 3,
                                   .addr_hi = {(uint32_t)(GUEST >> 32)}, .scratch = table.gpuAddress};
  uint32_t *cb = cb_buf.contents; const float reach = 1000;
  cb[4] = ROOT; cb[5] = TABLE; cb[7] = 1; cb[8] = (uint32_t)reach; cb[111] = (uint32_t)(GUEST >> 32);
  for (int i = 512; i < 523; i++) cb[i] = 1u << 16;
  const uint32_t to[11] = {TILES, PIXELS, 0, VIEW, 0, CAMERA, 0, CASCADES, RECORDS, LIGHT, RECORDS};
  PackEntry *e = heap.contents;
  for (int i = 0; i < 11; i++) if (to[i]) e[i].ptr = guest.gpuAddress + to[i];
  e[2].tex = n_id; e[6].tex = d_id;
  *(PackRoot *)root_buf.contents = (PackRoot){.cb = cb_buf.gpuAddress, .win = window.gpuAddress, .table = table.gpuAddress};
}

// Leaves the records in guest memory: a reader's dispatch can follow in the same way.
static uint32_t run(id<MTLComputePipelineState> p, int pack, const Case *c, int *stray) {
  uint32_t *r = at(RECORDS), *cb = cb_buf.contents;
  for (int i = 0; i < RECORD_WORDS; i++) r[i] = kIn;
  cb[9] = c->two;
  const uint64_t a = GUEST + c->first, b = GUEST + c->second; memcpy(at(TABLE + 128), &a, 8); memcpy(at(TABLE + 32), &b, 8);
  id<MTLCommandBuffer> q = [queue commandBuffer]; id<MTLComputeCommandEncoder> e = [q computeCommandEncoder];
  [e setComputePipelineState:p]; [e setBuffer:pack ? heap : env_buf offset:0 atIndex:0]; if (pack) [e setBuffer:root_buf offset:0 atIndex:2];
  [e dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)]; [e endEncoding];
  [q commit]; [q waitUntilCompleted];
  if (q.status != MTLCommandBufferStatusCompleted) { NSLog(@"%s: %@", c->name, q.error); exit(1); }
  for (int i = 0; i < RECORD_WORDS; i++) *stray += i != AT && r[i] != kIn;
  return r[AT];
}

static int check(const char *who, id<MTLComputePipelineState> p, int pack) {
  int wrong = 0, stray = 0;
  for (int i = 0; i < CASES; i++) {
    const uint32_t got = run(p, pack, &kCases[i], &stray); const int bad = got != kCases[i].want; wrong += bad;
    printf("%-13s %-30s want %08x got %08x %s\n", who, kCases[i].name, kCases[i].want, got, bad ? "WRONG" : "ok");
  }
  if (stray) printf("%s: %d words of other pixels changed\n", who, stray);
  return wrong + stray;
}

static id<MTLComputePipelineState> pipeline(id<MTLLibrary> lib, NSString *name, NSError *err) {
  id<MTLFunction> f = [lib newFunctionWithName:name];
  id<MTLComputePipelineState> p = f ? [dev newComputePipelineStateWithFunction:f error:&err] : nil;
  if (!p) { NSLog(@"%@: %@", name, err); exit(1); }
  return p;
}

int main(int argc, char **argv) { @autoreleasepool {
  if (argc < 2) { fprintf(stderr, "usage: %s SHADER.bin [PACK.metallib]\n", argv[0]); return 1; }
  dev = MTLCreateSystemDefaultDevice();
  if (!dev || !dev.supportsRaytracing) return 77;
  NSError *err = nil;
  queue = [dev newCommandQueue]; live = [dev newResidencySetWithDescriptor:[MTLResidencySetDescriptor new] error:&err];
  if (!live) { NSLog(@"%@", err); return 1; }
  setup(); [live commit]; [live requestResidency]; [queue addResidencySet:live];
  // Our version as the game makes it (gfxStageRouteFlags: NO_MSC and RT_NATIVE).
  setenv("XNATIVE_GPUC2", "1", 1);
  NSData *bin = [NSData dataWithContentsOfFile:@(argv[1])];
  gpuProgram prog; char why[160] = "";
  if (!bin || gpuOpen(bin.bytes, bin.length, &prog, why) != GPU_OK) { fprintf(stderr, "%s: %s\n", argv[1], why); return 1; }
  const ShaderCompileOpts so = {.flags = SHADER_OPT_ENGINE_ABI | SHADER_OPT_FAST_MATH | SHADER_OPT_NATIVE_BIND | SHADER_OPT_NO_MSC | SHADER_OPT_RT_NATIVE};
  gpuOptions go; gpuResult made; uint8_t key[32]; char *source = NULL; size_t bytes = 0;
  shaderBuildGpuOptions(&so, &go);
  if (gpuMetalKey(&prog, &go, &made, key, NULL, &source, &bytes) != GPU_OK) { fprintf(stderr, "text: %s\n", made.why); return 1; }
  NSString *text = [[NSString alloc] initWithBytes:source length:bytes encoding:NSUTF8StringEncoding];
  free(source); gpuFree(&made);
  const double t0 = CFAbsoluteTimeGetCurrent();
  if (gpuCompile(&prog, &go, &made) != GPU_OK) { fprintf(stderr, "library: %s\n", made.why); return 1; }
  const double t1 = CFAbsoluteTimeGetCurrent();
  // The fault: "was it hit" turned round, so that the bit is set on a miss.
  NSString *was = @"m126 = m126 && (0x0u != v4);", *fault = [text stringByReplacingOccurrencesOfString:was withString:@"m126 = m126 && (0x0u == v4);"];
  if (!text || [fault isEqualToString:text]) { NSLog(@"no text, or no place for the planted fault: %@", err); return 1; }
  id<MTLLibrary> ours = [dev newLibraryWithData:dispatch_data_create(made.lib, made.bytes, NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT) error:&err]; if (!ours) { NSLog(@"%@", err); return 1; }
  id<MTLLibrary> bad = [dev newLibraryWithSource:fault options:nil error:&err]; if (!bad) { NSLog(@"%@", err); return 1; }
  id<MTLComputePipelineState> mine = pipeline(ours, @"main0", err);
  printf("ours: library %.0f ms, pipeline %.0f ms, %zu bytes\n", (t1 - t0) * 1e3, (CFAbsoluteTimeGetCurrent() - t1) * 1e3, (size_t)made.bytes);
  const int wrong = check("ours", mine, 0), caught = check("planted fault", pipeline(bad, @"main0", err), 0);
  int pack = -1;
  if (argc > 2) {
    id<MTLLibrary> lib = [dev newLibraryWithURL:[NSURL fileURLWithPath:@(argv[2])] error:&err]; if (!lib) { NSLog(@"%@", err); return 1; }
    pack = check("pack", pipeline(lib, @"wl737_visibility", err), 1);
  }
  printf("[RAY_SHADOW_BIT] %d cases: ours wrong %d, planted fault wrong %d (must not be 0), pack wrong %d%s\n", CASES, wrong, caught, pack, pack < 0 ? " (not run)" : "");
  return wrong || !caught;
} }
