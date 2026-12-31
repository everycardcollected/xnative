// For the GPU test only. Writes two cs_6_6 probes with the project's own bitcode writer. All acceleration structures hold only triangles. A zero mask
// skips TraceRayInline, also in waves where only some lanes are active.
#include "backend/msc_host.h"

typedef struct {
  float origin[3], lo, direction[3], hi;
  uint32_t mask, reject_geometry_bits, instance_geometry, primitive;
} QueryRay;

typedef struct {
  uint32_t status;
  float distance;
  uint32_t geometry, primitive, instance, user;
  float u, v;
  uint32_t front, contribution;
  float tx, ty, ox, oy, ix, iy;
} QueryHit;
_Static_assert(sizeof(QueryRay) == 48 && sizeof(QueryHit) == 64, "RayQuery test ABI");

#define I(x) dxilConstI32(m, (x))
#define B(x) dxilConstI8(m, (x))
#define BIN(op,a,b) dxilBinop(m, DX_TY_I32, DX_BIN_##op, (a), (b), 0)
#define CALL(fn,...) dxilCall(m, DX_FN_##fn, (DxVal[]){__VA_ARGS__}, sizeof((DxVal[]){__VA_ARGS__})/sizeof(DxVal))
#define STATE(op) CALL(RQ_UINT, I(op), q)
#define AS_FLOAT(x) dxilCast(m, DX_TY_FLOAT, DX_CAST_BITCAST, (x))
#define AS_UINT(x) dxilCast(m, DX_TY_I32, DX_CAST_BITCAST, (x))

static DxVal queryHeap(DxilMod *m, DxVal index, uint32_t properties) {
  DxVal no = dxilConstI1(m, 0);
  DxVal handle = CALL(CREATE_HANDLE_HEAP, I(218), index, no, no);
  return CALL(ANNOTATE_HANDLE, I(216), handle, dxilConstResProps(m, properties, 0));
}

static void queryStore(DxilMod *m, DxVal out, DxVal offset, DxVal a, DxVal b, DxVal c, DxVal d) {
  DxVal unused = dxilConstUndef(m, DX_TY_I32);
  CALL(RAW_BUF_STORE_I32, I(140), out, offset, unused, a, b, c, d, B(15), I(4));
}

static void queryModule(int membership, uint8_t **bytes, size_t *size) {
  DxilMod *m = dxilModCreate(32, 1, 1, 32);
  assert(m);
  dxilEnableRootCb0(m, 4096);
  dxilSetBlock(m, dxilAddBlock(m));
  DxVal z = I(0), unused = dxilConstUndef(m, DX_TY_I32), no = dxilConstI1(m, 0);
  DxVal cbv = CALL(CREATE_HANDLE_BINDING, I(217), dxilConstResBind(m, 0, 0, 1, 2), z, no);
  cbv = CALL(ANNOTATE_HANDLE, I(216), cbv, dxilConstResProps(m, 13, 4096));
  DxVal cb = CALL(CB_LOAD_I32, I(59), cbv, I(26));
  DxVal index = dxilExtract(m, DX_TY_I32, cb, 3), flags = dxilExtract(m, DX_TY_I32, cb, 2);
  DxVal tlas = queryHeap(m, index, 16);
  DxVal out = queryHeap(m, BIN(ADD, index, I(1)), 4107);
  DxVal in = queryHeap(m, BIN(ADD, index, I(2)), 11);
  DxVal tid = CALL(THREAD_ID, I(93), z), src = BIN(MUL, tid, I(48)), dst = BIN(SHL, tid, I(6)), v[12];
  for (unsigned j = 0; j < 3; j++) {
    DxVal w = CALL(RAW_BUF_LOAD_I32, I(139), in, BIN(ADD, src, I(j*16)), unused, B(15), I(4));
    for (unsigned i = 0; i < 4; i++) v[j*4+i] = dxilExtract(m, DX_TY_I32, w, i);
  }
  uint32_t skip = dxilAddBlock(m), live = dxilAddBlock(m);
  dxilCondBr(m, dxilCmp(m, DX_ICMP_EQ, v[8], z), skip, live);
  dxilSetBlock(m, skip);
  CALL(RAW_BUF_STORE_I32, I(140), out, dst, unused, z, unused, unused, unused, B(1), I(4));
  dxilRetVoid(m);
  dxilSetBlock(m, live);
  DxVal q = CALL(RQ_ALLOC, I(178), z);
  CALL(RQ_TRACE, I(179), q, tlas, flags, v[8],
       AS_FLOAT(v[0]), AS_FLOAT(v[1]), AS_FLOAT(v[2]), AS_FLOAT(v[3]),
       AS_FLOAT(v[4]), AS_FLOAT(v[5]), AS_FLOAT(v[6]), AS_FLOAT(v[7]));
  uint32_t loop = dxilAddBlock(m), candidate = dxilAddBlock(m), accept = dxilAddBlock(m), done = dxilAddBlock(m);
  dxilBr(m, loop);
  dxilSetBlock(m, loop);
  dxilCondBr(m, CALL(RQ_PROCEED, I(180), q), candidate, done);
  dxilSetBlock(m, candidate);
  DxVal geometry = STATE(203), rejected;
  if (membership) {
    // ForceNonOpaque makes even the opaque geometry go through the callback.
    // Both instance and geometry fit in 16 bits in this fixture.
    DxVal instance = STATE(201), primitive = STATE(204);
    DxVal tag = BIN(OR, BIN(SHL, geometry, I(16)), instance);
    rejected = BIN(OR, BIN(XOR, v[10], tag), BIN(XOR, v[11], primitive));
  } else {
    DxVal bit = BIN(SHL, I(1), BIN(AND, geometry, I(31)));
    rejected = BIN(AND, v[9], bit);
  }
  dxilCondBr(m, dxilCmp(m, DX_ICMP_EQ, rejected, z), accept, loop);
  dxilSetBlock(m, accept);
  CALL(RQ_COMMIT, I(182), q);
  dxilBr(m, loop);
  dxilSetBlock(m, done);
  DxVal status = STATE(184);
  uint32_t hit = dxilAddBlock(m), miss = dxilAddBlock(m);
  dxilCondBr(m, dxilCmp(m, DX_ICMP_EQ, status, I(1)), hit, miss);
  dxilSetBlock(m, hit);
  DxVal t = AS_UINT(CALL(RQ_FLOAT, I(200), q)), g = STATE(209), p = STATE(210);
  DxVal instance = STATE(207), user = STATE(208);
  DxVal u = AS_UINT(CALL(RQ_VECTOR, I(194), q, B(0))), b = AS_UINT(CALL(RQ_VECTOR, I(194), q, B(1)));
  DxVal front = dxilCast(m, DX_TY_I32, DX_CAST_ZEXT, CALL(RQ_BOOL, I(192), q)), contribution = STATE(215);
  DxVal tx = AS_UINT(CALL(RQ_MATRIX, I(188), q, z, B(3))), ty = AS_UINT(CALL(RQ_MATRIX, I(188), q, I(1), B(3)));
  DxVal ox = AS_UINT(CALL(RQ_VECTOR, I(211), q, B(0))), oy = AS_UINT(CALL(RQ_VECTOR, I(211), q, B(1)));
  DxVal ix = AS_UINT(CALL(RQ_MATRIX, I(189), q, z, B(3))), iy = AS_UINT(CALL(RQ_MATRIX, I(189), q, I(1), B(3)));
  queryStore(m, out, BIN(ADD, dst, z), status, t, g, p);
  queryStore(m, out, BIN(ADD, dst, I(16)), instance, user, u, b);
  queryStore(m, out, BIN(ADD, dst, I(32)), front, contribution, tx, ty);
  queryStore(m, out, BIN(ADD, dst, I(48)), ox, oy, ix, iy);
  dxilRetVoid(m);
  dxilSetBlock(m, miss);
  CALL(RAW_BUF_STORE_I32, I(140), out, dst, unused, status, unused, unused, unused, B(1), I(4));
  dxilRetVoid(m);
  assert(!dxilSerialize(m, bytes, size));
  dxilModFree(m);
}
#undef AS_UINT
#undef AS_FLOAT
#undef STATE
#undef CALL
#undef BIN
#undef B
#undef I

static id<MTLComputePipelineState> queryPipeline(int membership) {
  uint8_t *a, *b, *lib;
  size_t na, nb, length;
  queryModule(membership, &a, &na);
  queryModule(membership, &b, &nb);
  assert(na == nb && !memcmp(a, b, na));
  free(b);
  char why[160] = {0};
  MscCompileOpts opts = {.compat_flags = 513, .validate_dxil = 1, .has_root_cbv = 1, .has_sampler_heap = 1};
  int rc = mscCompileDxil(a, na, &opts, &lib, &length, why);
  free(a);
  if (rc) fprintf(stderr, "MSC RayQuery failed: %s\n", why);
  assert(!rc && length);
  dispatch_data_t data = dispatch_data_create(lib, length, NULL, DISPATCH_DATA_DESTRUCTOR_FREE);
  NSError *error = nil;
  id<MTLLibrary> library = [device newLibraryWithData:data error:&error];
  if (!library) NSLog(@"%@", error);
  assert(library);
  id<MTLComputePipelineState> p = [device newComputePipelineStateWithFunction:
      [library newFunctionWithName:@"main"] error:&error];
  if (!p) NSLog(@"%@", error);
  assert(p && p.threadExecutionWidth == 32);
  return p;
}

// The BLAS after its eleventh refit and the converted TLAS.
// Exercise masks, disabled and empty instances, rejection, winding, near
// and far limits, both geometry slots and all committed state getters.
static void testRayQueries(id<MTLAccelerationStructure> tlas, Buf contributions) {
  enum { n = 6*4*8 };
  Buf input = buffer(n*sizeof(QueryRay)), output = buffer(n*sizeof(QueryHit));
  Buf header = buffer(64), heap = buffer(256), root = buffer(256), cb = buffer(4096);
  uint64_t *as = header.contents;
  as[0] = tlas.gpuResourceID._impl;
  as[1] = contributions.gpuAddress;
  // Directly indexed heap. Three uint64_t words per descriptor, index 0 null.
  uint64_t *h = heap.contents;
  h[3] = header.gpuAddress;
  h[6] = output.gpuAddress; h[8] = output.length;
  h[9] = input.gpuAddress; h[11] = input.length;
  *(uint64_t *)root.contents = cb.gpuAddress;
  ((uint32_t *)cb.contents)[107] = 1;
  MTL4ArgumentTableDescriptor *desc = [MTL4ArgumentTableDescriptor new];
  desc.maxBufferBindCount = 3;
  id<MTL4ArgumentTable> table = [device newArgumentTableWithDescriptor:desc error:NULL];
  assert(table);
  [table setAddress:heap.gpuAddress atIndex:0];
  [table setAddress:root.gpuAddress atIndex:1]; // unused sampler heap
  [table setAddress:root.gpuAddress atIndex:2];
  for (unsigned mode = 0; mode < 2; ++mode) {
    id<MTLComputePipelineState> p = queryPipeline(mode);
    ((uint32_t *)cb.contents)[106] = mode ? 2 : 0;
    for (unsigned j = 0; j < n; ++j) {
      unsigned i = j/32, tri = (j/8)%4, test = j%8;
      QueryRay ray = {{32*i+4*tri+0.25f, 0.25f, 0}, 0, {0,0,1}, 64, 1, 0, ((tri/2)<<16)|i, tri%2};
      if (test == 1) ray.mask = 0;
      if (test == 2) ray.mask = 2;
      if (test == 3) ray.lo = 32;
      if (test == 4) ray.hi = 24;
      if (test == 5) ray.primitive ^= 1;
      if (test == 6) ray.instance_geometry ^= 1;
      if (test == 7) { ray.instance_geometry ^= 1u<<16; ray.reject_geometry_bits = 3; }
      ((QueryRay *)input.contents)[j] = ray;
    }
    memset(output.contents, 0xa5, output.length);
    submit(^(Encoder e) {
      [e setComputePipelineState:p];
      [e setArgumentTable:table];
      [e dispatchThreadgroups:MTLSizeMake(n/32, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
    });
    for (unsigned j = 0; j < n; ++j) {
      unsigned i = j/32, tri = (j/8)%4, test = j%8;
      const QueryHit *hit = (const QueryHit *)output.contents + j;
      int expected = i != 1 && i != 5 && (test == 0 ||
          (!mode && (test == 5 || test == 6 || (test == 7 && (i == 4 || tri < 2)))));
      assert(hit->status == (unsigned)expected);
      if (!expected) {
        for (size_t k = sizeof(hit->status); k < sizeof(*hit); ++k) assert(((const uint8_t *)hit)[k] == 0xa5);
        continue;
      }
      assert(hit->instance == i && hit->user == 0x800001+i && hit->contribution == 0xf00000+i);
      assert(hit->geometry == tri/2 && hit->primitive == tri%2 && hit->distance == 25+i);
      assert(hit->front == ((tri >= 2) ^ !!(i & 2)));
      assert(hit->u == .25f && hit->v == (tri >= 2 ? .5f : .25f));
      assert(hit->ox == 4*tri+.25f && hit->oy == .25f);
      assert(hit->tx == 32*i && hit->ty == 0 && hit->ix == -32.f*i && hit->iy == 0);
    }
  }
  printf("PASS MSC RayQuery, dynamic masks, candidate rejection, membership, committed state (%u rays)\n", n*2);
}
