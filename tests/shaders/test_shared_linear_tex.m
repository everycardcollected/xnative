// Linear 2D textures made directly on the guest's memory, on real Metal 4. Guest memory (src/mem/mem.m) is a set of 16 MiB extents, each a placement
// heap (shared, untracked, 64 KiB sparse pages) with one `dense` buffer over all of it; the GPU sees guest addresses through placement-sparse window
// buffers whose 64 KiB tiles are mapped onto heap pages. A linear texture on `dense` at (first_page % 256) * 64 KiB + (va % 64 KiB) with the guest's
// row pitch lets GPU writes land in guest memory without a copy. The cases use guest layouts seen in the game (R32Float 256x256/1024 @+0x1a00,
// R16Float 256x256/512 @+0x1a00, RG32Float 64x64/512 @+0x9a00, RG16Uint 128x128/512 @+0x1a00, RGBA32Float 1x1/256 @+0xfd00, R32Uint 4x4/256). Needs
// the GPU; run with MTL_DEBUG_LAYER=1. SLT_SKIP_ATOMIC=1 leaves out e_atomic, SLT_SKIP_SPARSE_TEX=1 leaves out h: both make resources that may not be
// allowed, and the debug layer may abort there; what was printed before still counts. Output: "[SLT] <case> PASS|FAIL|INFO <detail>", "[SLT] SUMMARY
// pass=N fail=N info=N" before h and at the end. Exit: 0 passed, 1 a case failed or a GPU wait timed out, 77 no Metal 4 device. Must pass: align,
// create, a_* (raw reads), b_* (raw writes, padding), c_* (render target), d_* (both directions between queues), e_pfv, e_atomic if the device took
// it, f (neighbours), g_* (dense against sparse window). INFO only: the alignment table, numerical float paths with NaN and denormal words (a
// conversion, not damage: only raw paths through integer views must be bit-exact), e_swizzle, refused capabilities, h (a texture directly on a sparse
// window). Every GPU wait has a limit (TIMEOUT_MS). After a timeout the run issues no more work, releases every wait from the CPU and empties both
// queues before it ends: exiting with a blocked queue leaks driver memory.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
  PAGE = 65536, EXT_PAGES = 256, GUARD = 4096, TIMEOUT_MS = 5000,
  OUT_BYTES = 4 << 20, OUT_SLICE = 1 << 20, SRC_BYTES = 4 << 20, SRC_SLICE = 1 << 20, PRM_BYTES = 256 << 10, ARG_BYTES = 4096,
  WIN_BYTES = 64 << 20, WIN_TILE0 = 300,
};

// reporting
static int g_pass, g_fail, g_info;
typedef enum { ST_PASS, ST_FAIL, ST_INFO } St;
__attribute__((format(printf, 3, 4))) static void rep(const char *cs, St st, const char *fmt, ...) {
  static const char *nm[] = {"PASS", "FAIL", "INFO"};
  printf("[SLT] %-28s %s ", cs, nm[st]);
  va_list ap;
  va_start(ap, fmt);
  vprintf(fmt, ap);
  va_end(ap);
  printf("\n");
  if (st == ST_PASS) g_pass++; else if (st == ST_FAIL) g_fail++; else g_info++;
}
static const char *errs(NSError *e) { return e ? e.localizedDescription.UTF8String : "(no NSError)"; }

// formats and layouts
typedef struct { const char *name; MTLPixelFormat fmt, bits; unsigned bpp, comps, cb, isFloat; } Fmt;
static const Fmt F_R32F = {"R32Float", MTLPixelFormatR32Float, MTLPixelFormatR32Uint, 4, 1, 4, 1};
static const Fmt F_R16F = {"R16Float", MTLPixelFormatR16Float, MTLPixelFormatR16Uint, 2, 1, 2, 1};
static const Fmt F_RG32F = {"RG32Float", MTLPixelFormatRG32Float, MTLPixelFormatRG32Uint, 8, 2, 4, 1};
static const Fmt F_RGBA32F = {"RGBA32Float", MTLPixelFormatRGBA32Float, MTLPixelFormatRGBA32Uint, 16, 4, 4, 1};
static const Fmt F_RG16U = {"RG16Uint", MTLPixelFormatRG16Uint, MTLPixelFormatRG16Uint, 4, 2, 2, 0};
static const Fmt F_R32U = {"R32Uint", MTLPixelFormatR32Uint, MTLPixelFormatR32Uint, 4, 1, 4, 0};

typedef struct {
  const char *name;
  const Fmt *f;
  unsigned w, h, pitch, inpage;
  MTLTextureUsage usage;
  size_t off;  // byte offset in dense (= first_page * 64 KiB + inpage)
  int ok;
  __strong id<MTLTexture> tex, bits;  // bits = integer view (or tex itself for integer formats)
} Lay;

// Must match MSL `struct P`.
typedef struct { uint32_t w, h, comps, pitchw, k, pad0, pad1, pad2; } P;

typedef struct {
  __strong id<MTLDevice> dev;
  __strong id<MTL4CommandQueue> q[2];
  __strong id<MTLSharedEvent> done[2], xev;
  uint64_t doneVal[2], xval;
  __strong id<MTLResidencySet> rs;
  __strong id<MTLHeap> heap;
  __strong id<MTLBuffer> dense, win, out, src, prm, arg;
  __strong id<MTL4ArgumentTable> at;
  __strong id<MTLComputePipelineState> rd_u, rd_f, rd_h, wr_u, wr_f, wr_h, rd_bind, cp_u, rd_win, wr_win, at_add;
  __strong id<MTLRenderPipelineState> rp_r32f, rp_rg16u;
  uint8_t *base;
  size_t prmOff;
  unsigned nextPage;
  int wedged;
} Ctx;
static Ctx G;

// MSL
static const char *kMSL =
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "struct P { uint w; uint h; uint comps; uint pitchw; uint k; uint pad0; uint pad1; uint pad2; };\n"
    "static inline uint idx(uint2 g, constant P &p) { return (g.y * p.w + g.x) * p.comps; }\n"
    "kernel void rd_u(texture2d<uint, access::read> t [[texture(0)]], device uint *o [[buffer(0)]],\n"
    "                 constant P &p [[buffer(1)]], uint2 g [[thread_position_in_grid]]) {\n"
    "  if (g.x >= p.w || g.y >= p.h) return;\n"
    "  uint4 v = t.read(g); uint i = idx(g, p);\n"
    "  for (uint c = 0; c < p.comps; c++) o[i + c] = v[c];\n"
    "}\n"
    "kernel void rd_f(texture2d<float, access::read> t [[texture(0)]], device uint *o [[buffer(0)]],\n"
    "                 constant P &p [[buffer(1)]], uint2 g [[thread_position_in_grid]]) {\n"
    "  if (g.x >= p.w || g.y >= p.h) return;\n"
    "  float4 v = t.read(g); uint i = idx(g, p);\n"
    "  for (uint c = 0; c < p.comps; c++) o[i + c] = as_type<uint>(v[c]);\n"
    "}\n"
    "kernel void rd_h(texture2d<half, access::read> t [[texture(0)]], device uint *o [[buffer(0)]],\n"
    "                 constant P &p [[buffer(1)]], uint2 g [[thread_position_in_grid]]) {\n"
    "  if (g.x >= p.w || g.y >= p.h) return;\n"
    "  half4 v = t.read(g); uint i = idx(g, p);\n"
    "  for (uint c = 0; c < p.comps; c++) o[i + c] = uint(as_type<ushort>(v[c]));\n"
    "}\n"
    "kernel void wr_u(texture2d<uint, access::write> t [[texture(0)]], device const uint *s [[buffer(0)]],\n"
    "                 constant P &p [[buffer(1)]], uint2 g [[thread_position_in_grid]]) {\n"
    "  if (g.x >= p.w || g.y >= p.h) return;\n"
    "  uint4 v = uint4(0u); uint i = idx(g, p);\n"
    "  for (uint c = 0; c < p.comps; c++) v[c] = s[i + c];\n"
    "  t.write(v, g);\n"
    "}\n"
    "kernel void wr_f(texture2d<float, access::write> t [[texture(0)]], device const uint *s [[buffer(0)]],\n"
    "                 constant P &p [[buffer(1)]], uint2 g [[thread_position_in_grid]]) {\n"
    "  if (g.x >= p.w || g.y >= p.h) return;\n"
    "  float4 v = float4(0.0f); uint i = idx(g, p);\n"
    "  for (uint c = 0; c < p.comps; c++) v[c] = as_type<float>(s[i + c]);\n"
    "  t.write(v, g);\n"
    "}\n"
    "kernel void wr_h(texture2d<half, access::write> t [[texture(0)]], device const uint *s [[buffer(0)]],\n"
    "                 constant P &p [[buffer(1)]], uint2 g [[thread_position_in_grid]]) {\n"
    "  if (g.x >= p.w || g.y >= p.h) return;\n"
    "  half4 v = half4(0.0h); uint i = idx(g, p);\n"
    "  for (uint c = 0; c < p.comps; c++) v[c] = as_type<half>(ushort(s[i + c]));\n"
    "  t.write(v, g);\n"
    "}\n"
    "struct TexArg { texture2d<uint, access::read> t; };\n"
    "kernel void rd_bind(constant TexArg &a [[buffer(2)]], device uint *o [[buffer(0)]],\n"
    "                    constant P &p [[buffer(1)]], uint2 g [[thread_position_in_grid]]) {\n"
    "  if (g.x >= p.w || g.y >= p.h) return;\n"
    "  uint4 v = a.t.read(g); uint i = idx(g, p);\n"
    "  for (uint c = 0; c < p.comps; c++) o[i + c] = v[c];\n"
    "}\n"
    "kernel void cp_u(texture2d<uint, access::read> s [[texture(0)]], texture2d<uint, access::write> d [[texture(1)]],\n"
    "                 device uint *o [[buffer(0)]], constant P &p [[buffer(1)]], uint2 g [[thread_position_in_grid]]) {\n"
    "  if (g.x >= p.w || g.y >= p.h) return;\n"
    "  uint4 v = s.read(g); d.write(v, g); uint i = idx(g, p);\n"
    "  for (uint c = 0; c < p.comps; c++) o[i + c] = v[c];\n"
    "}\n"
    "kernel void rd_win(device const uint *w [[buffer(0)]], constant P &p [[buffer(1)]], device uint *o [[buffer(2)]],\n"
    "                   uint2 g [[thread_position_in_grid]]) {\n"
    "  if (g.x >= p.w || g.y >= p.h) return;\n"
    "  uint i = idx(g, p);\n"
    "  for (uint c = 0; c < p.comps; c++) o[i + c] = w[g.y * p.pitchw + g.x * p.comps + c];\n"
    "}\n"
    "kernel void wr_win(device uint *w [[buffer(0)]], constant P &p [[buffer(1)]], device const uint *s [[buffer(2)]],\n"
    "                   uint2 g [[thread_position_in_grid]]) {\n"
    "  if (g.x >= p.w || g.y >= p.h) return;\n"
    "  uint i = idx(g, p);\n"
    "  for (uint c = 0; c < p.comps; c++) w[g.y * p.pitchw + g.x * p.comps + c] = s[i + c];\n"
    "}\n"
    "struct VO { float4 pos [[position]]; };\n"
    "vertex VO vs_full(uint vid [[vertex_id]]) {\n"
    "  float2 uv = float2(float((vid << 1) & 2u), float(vid & 2u));\n"
    "  VO o; o.pos = float4(uv * 2.0f - 1.0f, 0.0f, 1.0f); return o;\n"
    "}\n"
    "fragment float4 fs_r32f(VO i [[stage_in]]) {\n"
    "  uint x = uint(i.pos.x), y = uint(i.pos.y);\n"
    "  return float4(float(x) + float(y) * 512.0f + 0.25f, 0.0f, 0.0f, 1.0f);\n"
    "}\n"
    "fragment uint4 fs_rg16u(VO i [[stage_in]]) {\n"
    "  uint x = uint(i.pos.x), y = uint(i.pos.y);\n"
    "  return uint4((x * 3u) ^ 0xa5a5u, y | 0x8000u, 0u, 1u);\n"
    "}\n";

// Separate library so a compiler refusal of texture atomics is a capability INFO, not a total failure.
static const char *kMSLAtomic =
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "struct P { uint w; uint h; uint comps; uint pitchw; uint k; uint pad0; uint pad1; uint pad2; };\n"
    "kernel void at_add(texture2d<uint, access::read_write> t [[texture(0)]], constant P &p [[buffer(1)]],\n"
    "                   uint2 g [[thread_position_in_grid]]) {\n"
    "  uint x = g.x / p.k;\n"
    "  if (x >= p.w || g.y >= p.h) return;\n"
    "  t.atomic_fetch_add(uint2(x, g.y), uint4(1u + ((x + g.y) & 3u)));\n"
    "}\n";

// patterns
static const uint32_t SP32[] = {0x00000000, 0xffffffff, 0x55555555, 0xaaaaaaaa, 0x7fc00001, 0x7f800001, 0xffc12345,
                                0x00000001, 0x807fffff, 0x80000000, 0x7fffffff, 0x7f800000, 0x3f800000, 0xa5a5a5a5};
static const uint32_t SP16[] = {0x0000, 0xffff, 0x5555, 0xaaaa, 0x8000, 0x7fff, 0x7e01,
                                0x7c01, 0xfe45, 0x0001, 0x83ff, 0x3c00, 0x5a5a};
static uint32_t hash32(uint32_t x) {
  x ^= x >> 16; x *= 0x7feb352dU; x ^= x >> 15; x *= 0x846ca68bU; x ^= x >> 16;
  return x;
}
// Every third word is a special (zero, ones, alternating, NaN payloads, denormals, extrema, sentinels); the rest hashed.
static uint32_t pat(uint32_t seed, size_t k, unsigned cb) {
  uint32_t v;
  if (k % 3 == 0) v = cb == 2 ? SP16[(k / 3 + seed) % (sizeof SP16 / 4)] : SP32[(k / 3 + seed) % (sizeof SP32 / 4)];
  else v = hash32((uint32_t)k * 2654435761u ^ seed * 0x9e3779b9u);
  return cb == 2 ? (v & 0xffff) : v;
}
// NaN or denormal: the only values a numerical (float/half) path may legitimately change.
static int conv_eligible(uint32_t v, unsigned cb) {
  if (cb == 2) { uint32_t e = (v >> 10) & 0x1f, m = v & 0x3ff; return m && (e == 0 || e == 0x1f); }
  uint32_t e = (v >> 23) & 0xff, m = v & 0x7fffff;
  return m && (e == 0 || e == 0xff);
}
static size_t nwords(const Lay *L, unsigned comps) { return (size_t)L->w * L->h * comps; }
static void gen(const Lay *L, uint32_t seed, uint32_t *e) {
  for (size_t k = 0, n = nwords(L, L->f->comps); k < n; k++) e[k] = pat(seed, k, L->f->cb);
}

// dense access, sentinels
static size_t reg_lo(const Lay *L) { return L->off - GUARD; }
static size_t reg_hi(const Lay *L) { return L->off + (size_t)L->h * L->pitch + GUARD; }
static int in_rows(const Lay *L, size_t pos) { return pos >= L->off && pos < L->off + (size_t)L->h * L->pitch; }
static int is_texel(const Lay *L, size_t pos) { return in_rows(L, pos) && (pos - L->off) % L->pitch < (size_t)L->w * L->f->bpp; }
// Guards (4 KiB before/after the footprint) hold 0xA5; row padding (and texel bytes before a GPU write) hold 0x5A.
static uint8_t sent_of(const Lay *L, size_t pos) { return in_rows(L, pos) ? 0x5A : 0xA5; }
static void fill_sentinels(const Lay *L) {
  for (size_t p = reg_lo(L), e = reg_hi(L); p < e; p++) G.base[p] = sent_of(L, p);
}
static size_t comp_pos(const Lay *L, unsigned x, unsigned y, unsigned c) {
  return L->off + (size_t)y * L->pitch + (size_t)x * L->f->bpp + (size_t)c * L->f->cb;
}
static uint32_t dget(const Lay *L, unsigned x, unsigned y, unsigned c) {
  const uint8_t *p = G.base + comp_pos(L, x, y, c);
  if (L->f->cb == 2) { uint16_t v; memcpy(&v, p, 2); return v; }
  uint32_t v; memcpy(&v, p, 4); return v;
}
static void dput(const Lay *L, unsigned x, unsigned y, unsigned c, uint32_t v) {
  uint8_t *p = G.base + comp_pos(L, x, y, c);
  if (L->f->cb == 2) { uint16_t s = (uint16_t)v; memcpy(p, &s, 2); } else memcpy(p, &v, 4);
}
static void dput_all(const Lay *L, const uint32_t *e) {
  for (unsigned y = 0; y < L->h; y++)
    for (unsigned x = 0; x < L->w; x++)
      for (unsigned c = 0; c < L->f->comps; c++) dput(L, x, y, c, e[((size_t)y * L->w + x) * L->f->comps + c]);
}

typedef struct { size_t bad, conv, clob; char d[640]; size_t dl; } Cmp;
static void cadd(Cmp *r, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void cadd(Cmp *r, const char *fmt, ...) {
  if (r->dl >= sizeof r->d - 1) return;
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(r->d + r->dl, sizeof r->d - r->dl, fmt, ap);
  va_end(ap);
  if (n > 0) r->dl += (size_t)n < sizeof r->d - r->dl ? (size_t)n : sizeof r->d - r->dl - 1;
}
static void cmp_word(Cmp *r, const char *where, size_t at, uint32_t exp, uint32_t got, int floatPath, unsigned cb) {
  if (exp == got) return;
  if (floatPath && conv_eligible(exp, cb)) {
    if (r->conv++ < 2) cadd(r, " conv%s@%zx exp=%08x got=%08x", where, at, exp, got);
    return;
  }
  if (r->bad++ < 4) cadd(r, " bad%s@%zx exp=%08x got=%08x", where, at, exp, got);
}
// Compares the texels in dense against `e` and every non-texel byte of the region against its sentinel.
static void check_dense(const Lay *L, const uint32_t *e, int floatPath, Cmp *r) {
  for (unsigned y = 0; y < L->h; y++)
    for (unsigned x = 0; x < L->w; x++)
      for (unsigned c = 0; c < L->f->comps; c++)
        cmp_word(r, "[dense]", comp_pos(L, x, y, c), e[((size_t)y * L->w + x) * L->f->comps + c], dget(L, x, y, c),
                 floatPath, L->f->cb);
  for (size_t p = reg_lo(L), end = reg_hi(L); p < end; p++) {
    if (is_texel(L, p)) continue;
    uint8_t s = sent_of(L, p);
    if (G.base[p] != s && r->clob++ < 4) cadd(r, " clob@%zx(%s) exp=%02x got=%02x", p, in_rows(L, p) ? "pad" : "guard", s, G.base[p]);
  }
}
static void check_out(const uint32_t *got, const uint32_t *e, size_t n, int floatPath, unsigned cb, Cmp *r) {
  for (size_t i = 0; i < n; i++) cmp_word(r, "[out]", i, e[i], got[i], floatPath, cb);
}
// Any bad word or clobbered byte fails; conversion-class differences are reported as detail only.
static void verdict(const char *cs, const Lay *L, const Cmp *r, const char *extra) {
  St st = (r->bad || r->clob) ? ST_FAIL : ST_PASS;
  rep(cs, st, "%s off=0x%zx %ux%u pitch=%u bad=%zu clobbered_bytes=%zu conv_only=%zu%s%s%s", L->f->name, L->off, L->w,
      L->h, L->pitch, r->bad, r->clob, r->conv, extra ? " " : "", extra ? extra : "", r->d);
}

// GPU submission (all waits bounded)
@interface SLTSubmit : NSObject
@property(strong) dispatch_semaphore_t sem;
@property(copy) NSString *err;
@property(strong) id<MTL4CommandAllocator> allocator;
@property(strong) id<MTL4CommandBuffer> cb;
@property uint64_t val;
@property int qi;
@end
@implementation SLTSubmit
@end

static uint64_t prm(const Lay *L, unsigned comps, unsigned k) {
  if (G.prmOff + 256 > PRM_BYTES) G.prmOff = 0;  // cases wait between submissions; 1024 slots is far more than any case uses
  P p = {L->w, L->h, comps, L->pitch / 4, k, 0, 0, 0};
  memcpy((uint8_t *)G.prm.contents + G.prmOff, &p, sizeof p);
  uint64_t a = G.prm.gpuAddress + G.prmOff;
  G.prmOff += 256;
  return a;
}
static id<MTL4CommandBuffer> begin_cb(SLTSubmit *s) {
  s.allocator = [G.dev newCommandAllocator];
  s.cb = [G.dev newCommandBuffer];
  if (!s.allocator || !s.cb) return nil;
  [s.cb beginCommandBufferWithAllocator:s.allocator];
  return s.cb;
}
// waitX/signalX: cross-queue event values (0 = none). The per-queue `done` event is signalled after the commit.
static void commit_cb(SLTSubmit *s, int qi, uint64_t waitX, uint64_t signalX) {
  s.sem = dispatch_semaphore_create(0);
  s.qi = qi;
  MTL4CommitOptions *o = [MTL4CommitOptions new];
  SLTSubmit *ref = s;
  [o addFeedbackHandler:^(id<MTL4CommitFeedback> f) {
    if (f.error) ref.err = f.error.description;
    dispatch_semaphore_signal(ref.sem);
  }];
  if (waitX) [G.q[qi] waitForEvent:G.xev value:waitX];
  id<MTL4CommandBuffer> arr[1] = {s.cb};
  [G.q[qi] commit:arr count:1 options:o];
  if (signalX) [G.q[qi] signalEvent:G.xev value:signalX];
  s.val = ++G.doneVal[qi];
  [G.q[qi] signalEvent:G.done[qi] value:s.val];
}
static int wait_cb(SLTSubmit *s, const char *cs) {
  if (![G.done[s.qi] waitUntilSignaledValue:s.val timeoutMS:TIMEOUT_MS]) {
    rep(cs, ST_FAIL, "GPU timeout after %d ms on queue HW%d (value %llu); no further GPU work is issued", TIMEOUT_MS, s.qi,
        (unsigned long long)s.val);
    G.wedged = 1;
    return 1;
  }
  if (dispatch_semaphore_wait(s.sem, dispatch_time(DISPATCH_TIME_NOW, 2000 * NSEC_PER_MSEC)))
    rep(cs, ST_INFO, "commit feedback not delivered within 2 s after completion (GPU error status unknown)");
  if (s.err) { rep(cs, ST_FAIL, "GPU error: %s", s.err.UTF8String); return 1; }
  return 0;
}
static int run1(SLTSubmit *s, int qi, const char *cs) { commit_cb(s, qi, 0, 0); return wait_cb(s, cs); }
static int skip_wedged(const char *cs) {
  if (!G.wedged) return 0;
  rep(cs, ST_FAIL, "skipped: earlier GPU timeout");
  return 1;
}

static void bind_tex(unsigned i, id<MTLTexture> t) { [G.at setTexture:t.gpuResourceID atIndex:i]; }
static void bind_buf(unsigned i, id<MTLBuffer> b, size_t off) { [G.at setAddress:b.gpuAddress + off atIndex:i]; }
static void bind_addr(unsigned i, uint64_t a) { [G.at setAddress:a atIndex:i]; }
static void disp(id<MTL4ComputeCommandEncoder> e, id<MTLComputePipelineState> ps, unsigned gw, unsigned gh) {
  [e setComputePipelineState:ps];
  [e setArgumentTable:G.at];
  [e dispatchThreads:MTLSizeMake(gw, gh, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
}
static void dbarrier(id<MTL4ComputeCommandEncoder> e) {
  [e barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionDevice];
}
static uint32_t *outp(unsigned slice) { return (uint32_t *)((uint8_t *)G.out.contents + (size_t)slice * OUT_SLICE); }
static uint32_t *srcp(unsigned slice) { return (uint32_t *)((uint8_t *)G.src.contents + (size_t)slice * SRC_SLICE); }

// layout creation (case 2)
static NSUInteger lin_align(MTLPixelFormat f) { return [G.dev minimumLinearTextureAlignmentForPixelFormat:f]; }
// fixedOff == 0: next free page range (one gap page between layouts); otherwise use fixedOff verbatim.
static int create_lay(Lay *L, size_t fixedOff, int mandatory) {
  St bad = mandatory ? ST_FAIL : ST_INFO;
  char cs[64];
  snprintf(cs, sizeof cs, "create_%s", L->name);
  L->ok = 0;
  L->off = fixedOff ? fixedOff : (size_t)G.nextPage * PAGE + L->inpage;
  size_t end = L->off + (size_t)L->h * L->pitch + GUARD;
  if (L->off < GUARD || end > (size_t)EXT_PAGES * PAGE) {
    rep(cs, ST_FAIL, "layout does not fit in the 16 MiB extent (off=0x%zx end=0x%zx)", L->off, end);
    return 0;
  }
  G.nextPage = (unsigned)((end + PAGE - 1) / PAGE) + 1;
  NSUInteger A = lin_align(L->f->fmt), Ab = lin_align(L->f->bits), Am = A > Ab ? A : Ab;
  size_t first = L->off / PAGE, last = (L->off + (size_t)(L->h - 1) * L->pitch + (size_t)L->w * L->f->bpp - 1) / PAGE;
  if (L->off % Am || L->pitch % Am || L->pitch < L->w * L->f->bpp) {
    rep(cs, bad, "capability rejected (not created): %s off=0x%zx pitch=%u row_bytes=%u align(fmt)=%lu align(view)=%lu",
        L->f->name, L->off, L->pitch, L->w * L->f->bpp, (unsigned long)A, (unsigned long)Ab);
    return 0;
  }
  MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:L->f->fmt width:L->w height:L->h mipmapped:NO];
  td.textureType = MTLTextureType2D;
  td.storageMode = MTLStorageModeShared;
  td.hazardTrackingMode = MTLHazardTrackingModeUntracked;
  td.mipmapLevelCount = 1;
  td.arrayLength = 1;
  td.sampleCount = 1;
  td.usage = L->usage;
  L->tex = [G.dense newTextureWithDescriptor:td offset:L->off bytesPerRow:L->pitch];
  if (!L->tex) {
    rep(cs, bad, "capability rejected: newTextureWithDescriptor:offset:bytesPerRow: returned nil (%s off=0x%zx pitch=%u usage=0x%lx)",
        L->f->name, L->off, L->pitch, (unsigned long)L->usage);
    return 0;
  }
  if (L->tex.buffer != G.dense || L->tex.bufferOffset != L->off || L->tex.bufferBytesPerRow != L->pitch) {
    rep(cs, ST_FAIL, "texture does not alias dense as requested: buffer=%s offset=0x%lx bytesPerRow=%lu",
        L->tex.buffer == G.dense ? "dense" : "OTHER", (unsigned long)L->tex.bufferOffset, (unsigned long)L->tex.bufferBytesPerRow);
    return 0;
  }
  if (L->f->bits != L->f->fmt) {
    L->bits = (L->usage & MTLTextureUsagePixelFormatView) ? [L->tex newTextureViewWithPixelFormat:L->f->bits] : nil;
    if (!L->bits) { rep(cs, bad, "integer view of %s returned nil", L->f->name); return 0; }
  } else {
    L->bits = L->tex;
  }
  L->ok = 1;
  rep(cs, ST_PASS, "%s %ux%u pitch=%u off=0x%zx page=%zu+0x%zx pages=%zu..%zu (%zu) align=%lu usage=0x%lx", L->f->name, L->w,
      L->h, L->pitch, L->off, first, L->off % PAGE, first, last, last - first + 1, (unsigned long)Am, (unsigned long)L->usage);
  return 1;
}

static const MTLTextureUsage U_RW = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsagePixelFormatView;

// case a: CPU writes -> GPU reads (direct + bindless)
static void case_a(Lay *L, uint32_t seed) {
  char cs[64];
  snprintf(cs, sizeof cs, "a_cpu2gpu_%s", L->name);
  if (skip_wedged(cs)) return;
  if (!L->ok) { rep(cs, ST_FAIL, "layout unavailable"); return; }
  size_t n = nwords(L, L->f->comps);
  uint32_t *e = malloc(n * 4);
  gen(L, seed, e);
  fill_sentinels(L);
  dput_all(L, e);
  memset(G.out.contents, 0xEE, OUT_BYTES);
  MTLResourceID rid = L->bits.gpuResourceID;
  memcpy(G.arg.contents, &rid, sizeof rid);
  SLTSubmit *s = [SLTSubmit new];
  id<MTL4CommandBuffer> cb = begin_cb(s);
  id<MTL4ComputeCommandEncoder> ce = cb ? [cb computeCommandEncoder] : nil;
  if (!ce) { rep(cs, ST_FAIL, "command buffer/encoder creation failed"); free(e); return; }
  bind_tex(0, L->bits); bind_buf(0, G.out, 0); bind_addr(1, prm(L, L->f->comps, 0));
  disp(ce, G.rd_u, L->w, L->h);
  bind_buf(0, G.out, OUT_SLICE); bind_buf(2, G.arg, 0);
  disp(ce, G.rd_bind, L->w, L->h);
  if (L->f->isFloat) { bind_tex(0, L->tex); bind_buf(0, G.out, 2 * OUT_SLICE); disp(ce, L->f->cb == 2 ? G.rd_h : G.rd_f, L->w, L->h); }
  [ce endEncoding];
  [cb endCommandBuffer];
  if (run1(s, 0, cs)) { free(e); return; }
  Cmp r0 = {0}, r1 = {0}, r2 = {0};
  check_out(outp(0), e, n, 0, L->f->cb, &r0);
  verdict(cs, L, &r0, L->f->isFloat ? "path=direct_argtable_int_view" : "path=direct_argtable");
  char cs1[64];
  snprintf(cs1, sizeof cs1, "a_bindless_%s", L->name);
  check_out(outp(1), e, n, 0, L->f->cb, &r1);
  verdict(cs1, L, &r1, "path=argbuf_MTLResourceID");
  if (L->f->isFloat) {
    char cs2[64];
    snprintf(cs2, sizeof cs2, "a_floatread_%s", L->name);
    check_out(outp(2), e, n, 1, L->f->cb, &r2);
    // Numerical path: non-special words must be exact (FAIL otherwise); NaN/denormal changes are conversion-only.
    if (r2.bad) verdict(cs2, L, &r2, "path=float_read+as_type");
    else rep(cs2, ST_INFO, "%s float read+as_type: non-special words exact; conversion_only(NaN/denorm)=%zu%s", L->f->name, r2.conv, r2.d);
  }
  free(e);
}

// case b: GPU writes -> CPU reads dense (zero copy)
static void case_b(Lay *L, uint32_t seed) {
  for (int fp = 0; fp < (L->f->isFloat ? 2 : 1); fp++) {
    char cs[64];
    snprintf(cs, sizeof cs, fp ? "b_floatwrite_%s" : "b_gpu2cpu_%s", L->name);
    if (skip_wedged(cs)) return;
    if (!L->ok) { rep(cs, ST_FAIL, "layout unavailable"); return; }
    size_t n = nwords(L, L->f->comps);
    uint32_t *e = malloc(n * 4);
    gen(L, seed + (uint32_t)fp, e);
    memcpy(srcp(0), e, n * 4);
    fill_sentinels(L);
    SLTSubmit *s = [SLTSubmit new];
    id<MTL4CommandBuffer> cb = begin_cb(s);
    id<MTL4ComputeCommandEncoder> ce = cb ? [cb computeCommandEncoder] : nil;
    if (!ce) { rep(cs, ST_FAIL, "command buffer/encoder creation failed"); free(e); return; }
    bind_tex(0, fp ? L->tex : L->bits); bind_buf(0, G.src, 0); bind_addr(1, prm(L, L->f->comps, 0));
    disp(ce, fp ? (L->f->cb == 2 ? G.wr_h : G.wr_f) : G.wr_u, L->w, L->h);
    [ce endEncoding];
    [cb endCommandBuffer];
    if (run1(s, 0, cs)) { free(e); return; }
    Cmp r = {0};
    check_dense(L, e, fp, &r);
    if (fp && !r.bad && !r.clob)
      rep(cs, ST_INFO, "%s float write: non-special words exact, padding/guards intact; conversion_only(NaN/denorm)=%zu%s",
          L->f->name, r.conv, r.d);
    else verdict(cs, L, &r, fp ? "path=float_write" : "path=int_view_write");
    free(e);
  }
}

// case c: render target clear + scissored draw
static void case_c(Lay *L, MTLScissorRect sc) {
  char cs[64];
  snprintf(cs, sizeof cs, "c_render_%s", L->name);
  if (skip_wedged(cs)) return;
  if (!L->ok) { rep(cs, ST_FAIL, "layout unavailable"); return; }
  int isU = L->f->fmt == MTLPixelFormatRG16Uint;
  id<MTLRenderPipelineState> rp = isU ? G.rp_rg16u : G.rp_r32f;
  if (!rp) { rep(cs, ST_FAIL, "render pipeline unavailable"); return; }
  size_t n = nwords(L, L->f->comps);
  uint32_t *e = malloc(n * 4);
  const float clearF = 1234.5f;
  uint32_t clearBits;
  memcpy(&clearBits, &clearF, 4);
  for (unsigned y = 0; y < L->h; y++)
    for (unsigned x = 0; x < L->w; x++) {
      int in = x >= sc.x && x < sc.x + sc.width && y >= sc.y && y < sc.y + sc.height;
      size_t i = ((size_t)y * L->w + x) * L->f->comps;
      if (isU) {
        e[i] = in ? ((x * 3u) ^ 0xa5a5u) : 0x1234u;
        e[i + 1] = in ? (y | 0x8000u) : 0xfedcu;
      } else {
        float v = (float)x + (float)y * 512.0f + 0.25f;
        uint32_t b;
        memcpy(&b, &v, 4);
        e[i] = in ? b : clearBits;
      }
    }
  fill_sentinels(L);
  MTL4RenderPassDescriptor *rpd = [MTL4RenderPassDescriptor new];
  rpd.colorAttachments[0].texture = L->tex;
  rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
  rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
  rpd.colorAttachments[0].clearColor = isU ? MTLClearColorMake(0x1234, 0xfedc, 0, 0) : MTLClearColorMake(clearF, 0, 0, 0);
  SLTSubmit *s = [SLTSubmit new];
  id<MTL4CommandBuffer> cb = begin_cb(s);
  id<MTL4RenderCommandEncoder> re = cb ? [cb renderCommandEncoderWithDescriptor:rpd] : nil;
  if (!re) {
    rep(cs, ST_FAIL, "renderCommandEncoderWithDescriptor returned nil for a linear %s render target", L->f->name);
    if (cb) [cb endCommandBuffer];
    free(e);
    return;
  }
  [re setRenderPipelineState:rp];
  [re setViewport:(MTLViewport){0, 0, (double)L->w, (double)L->h, 0, 1}];
  [re setScissorRect:sc];
  [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
  [re endEncoding];
  [cb endCommandBuffer];
  if (run1(s, 0, cs)) { free(e); return; }
  Cmp r = {0};
  check_dense(L, e, 0, &r);
  char ex[96];
  snprintf(ex, sizeof ex, "scissor=(%lu,%lu %lux%lu) clear+draw", (unsigned long)sc.x, (unsigned long)sc.y,
           (unsigned long)sc.width, (unsigned long)sc.height);
  verdict(cs, L, &r, ex);
  free(e);
}

// case d: cross-queue producer -> consumer
static void case_d(Lay *X, Lay *Y, int prodQ, uint32_t seed) {
  int consQ = 1 - prodQ;
  char cs[64];
  snprintf(cs, sizeof cs, "d_HW%d_to_HW%d", prodQ, consQ);
  if (skip_wedged(cs)) return;
  if (!X->ok || !Y->ok) { rep(cs, ST_FAIL, "layout unavailable"); return; }
  size_t n = nwords(X, X->f->comps);
  uint32_t *e = malloc(n * 4);
  gen(X, seed, e);
  memcpy(srcp(0), e, n * 4);
  fill_sentinels(X);
  fill_sentinels(Y);
  memset(G.out.contents, 0xEE, OUT_SLICE);
  SLTSubmit *sc = [SLTSubmit new], *sp = [SLTSubmit new];
  id<MTL4CommandBuffer> ccb = begin_cb(sc), pcb = begin_cb(sp);
  id<MTL4ComputeCommandEncoder> ce = ccb ? [ccb computeCommandEncoder] : nil;
  if (!ce) { rep(cs, ST_FAIL, "consumer encoder creation failed"); free(e); return; }
  bind_tex(0, X->bits); bind_tex(1, Y->bits); bind_buf(0, G.out, 0); bind_addr(1, prm(X, X->f->comps, 0));
  disp(ce, G.cp_u, X->w, X->h);
  [ce endEncoding];
  [ccb endCommandBuffer];
  id<MTL4ComputeCommandEncoder> pe = pcb ? [pcb computeCommandEncoder] : nil;
  if (!pe) { rep(cs, ST_FAIL, "producer encoder creation failed (consumer not committed)"); free(e); return; }
  bind_tex(0, X->bits); bind_buf(0, G.src, 0); bind_addr(1, prm(X, X->f->comps, 0));
  disp(pe, G.wr_u, X->w, X->h);
  [pe endEncoding];
  [pcb endCommandBuffer];
  uint64_t v = ++G.xval;
  commit_cb(sc, consQ, v, 0);  // consumer queued first: it must really wait on the event
  commit_cb(sp, prodQ, 0, v);
  int bad = wait_cb(sp, cs);
  bad |= wait_cb(sc, cs);
  if (bad) { free(e); return; }
  Cmp rx = {0}, ry = {0}, ro = {0};
  check_dense(X, e, 0, &rx);
  check_dense(Y, e, 0, &ry);
  check_out(outp(0), e, n, 0, X->f->cb, &ro);
  Cmp all = {0};
  all.bad = rx.bad + ry.bad + ro.bad;
  all.clob = rx.clob + ry.clob;
  cadd(&all, " X:%s Y:%s out:%s", rx.d, ry.d, ro.d);
  char ex[128];
  snprintf(ex, sizeof ex, "producer=HW%d wr X(off=0x%zx) -> event %llu -> consumer=HW%d cp X->Y(off=0x%zx)+buf", prodQ, X->off,
           (unsigned long long)v, consQ, Y->off);
  verdict(cs, Y, &all, ex);
  free(e);
}

// case e: pixel-format views, swizzle, atomics
static void case_e_pfv(Lay *L, uint32_t seed) {
  for (int dir = 0; dir < 2; dir++) {
    char cs[64];
    snprintf(cs, sizeof cs, dir ? "e_pfv_float2int_%s" : "e_pfv_int2float_%s", L->name);
    if (skip_wedged(cs)) return;
    if (!L->ok || L->bits == L->tex) { rep(cs, ST_FAIL, "layout/view unavailable"); return; }
    size_t n = nwords(L, L->f->comps);
    uint32_t *e = malloc(n * 4);
    gen(L, seed + (uint32_t)dir * 17u, e);
    memcpy(srcp(0), e, n * 4);
    fill_sentinels(L);
    memset(G.out.contents, 0xEE, 2 * OUT_SLICE);
    SLTSubmit *s = [SLTSubmit new];
    id<MTL4CommandBuffer> cb = begin_cb(s);
    id<MTL4ComputeCommandEncoder> ce = cb ? [cb computeCommandEncoder] : nil;
    if (!ce) { rep(cs, ST_FAIL, "command buffer/encoder creation failed"); free(e); return; }
    uint64_t pa = prm(L, L->f->comps, 0);
    id<MTLComputePipelineState> fr = L->f->cb == 2 ? G.rd_h : G.rd_f, fw = L->f->cb == 2 ? G.wr_h : G.wr_f;
    bind_buf(0, G.src, 0); bind_addr(1, pa);
    if (!dir) {  // write bits through the integer view, read through the float texture (and the int view)
      bind_tex(0, L->bits); disp(ce, G.wr_u, L->w, L->h);
      dbarrier(ce);
      bind_tex(0, L->tex); bind_buf(0, G.out, 0); disp(ce, fr, L->w, L->h);
      bind_tex(0, L->bits); bind_buf(0, G.out, OUT_SLICE); disp(ce, G.rd_u, L->w, L->h);
    } else {  // write through the float texture (as_type), read bits through the integer view
      bind_tex(0, L->tex); disp(ce, fw, L->w, L->h);
      dbarrier(ce);
      bind_tex(0, L->bits); bind_buf(0, G.out, 0); disp(ce, G.rd_u, L->w, L->h);
    }
    [ce endEncoding];
    [cb endCommandBuffer];
    if (run1(s, 0, cs)) { free(e); return; }
    Cmp rd = {0}, ro = {0}, ri = {0};
    check_dense(L, e, dir, &rd);  // int write: raw-bit exact; float write: conversion classified
    check_out(outp(0), e, n, 1, L->f->cb, &ro);
    if (!dir) check_out(outp(1), e, n, 0, L->f->cb, &ri);
    Cmp all = {0};
    all.bad = rd.bad + ro.bad + ri.bad;
    all.clob = rd.clob;
    all.conv = rd.conv + ro.conv;
    cadd(&all, " dense:%s floatpath:%s intview:%s", rd.d, ro.d, ri.d);
    verdict(cs, L, &all, dir ? "float_write->int_view_read (NaN/denorm changes = conversion_only)"
                             : "int_view_write(raw, bit-exact)->float_read(conversion classified)+int_view_read(bit-exact)");
    free(e);
  }
}

static void case_e_swizzle(Lay *L, uint32_t seed) {
  const char *cs = "e_swizzle_GR01";
  if (skip_wedged(cs)) return;
  if (!L->ok || L->f->comps != 2) { rep(cs, ST_INFO, "layout unavailable"); return; }
  id<MTLTexture> sv = [L->tex newTextureViewWithPixelFormat:L->f->bits textureType:MTLTextureType2D levels:NSMakeRange(0, 1)
                                                     slices:NSMakeRange(0, 1)
                                                    swizzle:MTLTextureSwizzleChannelsMake(MTLTextureSwizzleGreen, MTLTextureSwizzleRed,
                                                                                          MTLTextureSwizzleZero, MTLTextureSwizzleOne)];
  if (!sv) { rep(cs, ST_INFO, "capability rejected: swizzled %s view returned nil", L->f->name); return; }
  size_t n = nwords(L, 2);
  uint32_t *e = malloc(n * 4), *e4 = malloc(n * 2 * 4);
  gen(L, seed, e);
  fill_sentinels(L);
  dput_all(L, e);
  for (size_t t = 0; t < (size_t)L->w * L->h; t++) { e4[t * 4] = e[t * 2 + 1]; e4[t * 4 + 1] = e[t * 2]; e4[t * 4 + 2] = 0; e4[t * 4 + 3] = 1; }
  SLTSubmit *s = [SLTSubmit new];
  id<MTL4CommandBuffer> cb = begin_cb(s);
  id<MTL4ComputeCommandEncoder> ce = cb ? [cb computeCommandEncoder] : nil;
  if (!ce) { rep(cs, ST_INFO, "command buffer/encoder creation failed"); free(e); free(e4); return; }
  bind_tex(0, sv); bind_buf(0, G.out, 0); bind_addr(1, prm(L, 4, 0));
  disp(ce, G.rd_u, L->w, L->h);
  [ce endEncoding];
  [cb endCommandBuffer];
  if (run1(s, 0, cs)) { free(e); free(e4); return; }
  Cmp r = {0};
  check_out(outp(0), e4, n * 2, 0, 4, &r);
  rep(cs, ST_INFO, "%s integer view with swizzle(G,R,0,1), read(): mismatched_words=%zu of %zu (%s)%s", L->f->name, r.bad,
      n * 2, r.bad ? "swizzle not applied as expected" : "swizzle honoured", r.d);
  free(e);
  free(e4);
}

static void case_e_atomic(Lay *L) {
  const char *cs = "e_atomic_R32Uint";
  if (skip_wedged(cs)) return;
  if (getenv("SLT_SKIP_ATOMIC")) { rep(cs, ST_INFO, "skipped by SLT_SKIP_ATOMIC"); return; }
  printf("[SLT] %-28s INFO attempting ShaderAtomic linear texture + texture atomic_fetch_add pipeline\n", cs);
  fflush(stdout);
  NSError *err = nil;
  MTLCompileOptions *co = [MTLCompileOptions new];
  co.mathMode = MTLMathModeSafe;
  id<MTLLibrary> lib = [G.dev newLibraryWithSource:@(kMSLAtomic) options:co error:&err];
  id<MTLFunction> fn = lib ? [lib newFunctionWithName:@"at_add"] : nil;
  G.at_add = fn ? [G.dev newComputePipelineStateWithFunction:fn error:&err] : nil;
  if (!G.at_add) { rep(cs, ST_INFO, "capability rejected: texture-atomic pipeline unavailable: %s", errs(err)); return; }
  [G.rs addAllocation:G.at_add];
  [G.rs commit];
  if (!create_lay(L, 0, 0)) { rep(cs, ST_INFO, "capability rejected: ShaderAtomic linear texture not created (see create line)"); return; }
  const unsigned K = 16;
  size_t n = nwords(L, 1);
  uint32_t *base = malloc(n * 4), *e = malloc(n * 4);
  gen(L, 99, base);
  for (unsigned y = 0; y < L->h; y++)
    for (unsigned x = 0; x < L->w; x++) {
      size_t i = (size_t)y * L->w + x;
      e[i] = base[i] + K * (1u + ((x + y) & 3u));  // wraps mod 2^32 for 0xffffffff etc.
    }
  fill_sentinels(L);
  dput_all(L, base);
  SLTSubmit *s = [SLTSubmit new];
  id<MTL4CommandBuffer> cb = begin_cb(s);
  id<MTL4ComputeCommandEncoder> ce = cb ? [cb computeCommandEncoder] : nil;
  if (!ce) { rep(cs, ST_FAIL, "command buffer/encoder creation failed"); free(base); free(e); return; }
  bind_tex(0, L->tex); bind_addr(1, prm(L, 1, K));
  disp(ce, G.at_add, L->w * K, L->h);
  [ce endEncoding];
  [cb endCommandBuffer];
  if (run1(s, 0, cs)) { free(base); free(e); return; }
  Cmp r = {0};
  check_dense(L, e, 0, &r);
  verdict(cs, L, &r, "K=16 threads/texel atomic_fetch_add(1+((x+y)&3)) from mixed bases (incl. wrap)");
  free(base);
  free(e);
}

// case f: adjacent textures + sentinels
static void case_f(Lay *Ls, unsigned nl) {
  const char *cs = "f_adjacent_sentinels";
  if (skip_wedged(cs)) return;
  for (unsigned i = 0; i < nl; i++)
    if (!Ls[i].ok) { rep(cs, ST_FAIL, "layout %s unavailable", Ls[i].name); return; }
  uint32_t *e[8] = {0};
  for (unsigned i = 0; i < nl; i++) fill_sentinels(&Ls[i]);
  SLTSubmit *s = [SLTSubmit new];
  id<MTL4CommandBuffer> cb = begin_cb(s);
  id<MTL4ComputeCommandEncoder> ce = cb ? [cb computeCommandEncoder] : nil;
  if (!ce) { rep(cs, ST_FAIL, "command buffer/encoder creation failed"); return; }
  for (unsigned i = 0; i < nl; i++) {
    Lay *L = &Ls[i];
    size_t n = nwords(L, L->f->comps);
    e[i] = malloc(n * 4);
    gen(L, 500 + i, e[i]);
    memcpy(srcp(i), e[i], n * 4);
    bind_tex(0, L->bits); bind_buf(0, G.src, (size_t)i * SRC_SLICE); bind_addr(1, prm(L, L->f->comps, 0));
    disp(ce, G.wr_u, L->w, L->h);
  }
  [ce endEncoding];
  [cb endCommandBuffer];
  if (!run1(s, 0, cs)) {
    size_t tb = 0, tc = 0;
    for (unsigned i = 0; i < nl; i++) {
      Cmp r = {0};
      check_dense(&Ls[i], e[i], 0, &r);
      char c2[64];
      snprintf(c2, sizeof c2, "f_%s", Ls[i].name);
      verdict(c2, &Ls[i], &r, "neighbour-sentinel region");
      tb += r.bad;
      tc += r.clob;
    }
    rep(cs, (tb || tc) ? ST_FAIL : ST_PASS, "%u textures, gap=%u B between footprints; total bad_words=%zu clobbered_bytes=%zu", nl,
        GUARD, tb, tc);
  }
  for (unsigned i = 0; i < nl; i++) free(e[i]);
}

// case g: dense texture <-> placement-sparse window aliasing
static uint64_t win_addr(const Lay *L) { return G.win.gpuAddress + (uint64_t)WIN_TILE0 * PAGE + L->off % PAGE; }
static int map_window(Lay *L) {
  const char *cs = "g_map_window";
  if (skip_wedged(cs)) return 0;
  if (!G.win) { rep(cs, ST_FAIL, "no placement-sparse window buffer"); return 0; }
  size_t p0 = L->off / PAGE, p1 = (L->off + (size_t)L->h * L->pitch - 1) / PAGE;
  MTL4UpdateSparseBufferMappingOperation op = {MTLSparseTextureMappingModeMap, NSMakeRange(WIN_TILE0, p1 - p0 + 1), p0};
  [G.q[0] updateBufferMappings:G.win heap:G.heap operations:&op count:1];
  uint64_t v = ++G.doneVal[0];
  [G.q[0] signalEvent:G.done[0] value:v];
  if (![G.done[0] waitUntilSignaledValue:v timeoutMS:TIMEOUT_MS]) {
    rep(cs, ST_FAIL, "updateBufferMappings did not complete in %d ms", TIMEOUT_MS);
    G.wedged = 1;
    return 0;
  }
  rep(cs, ST_PASS, "window tiles %u..%zu -> heap tiles %zu..%zu (texture %s off=0x%zx)", WIN_TILE0, WIN_TILE0 + p1 - p0, p0, p1,
      L->name, L->off);
  return 1;
}
// dir 0: texture write -> window read; dir 1: window write -> texture read. sameCB: one CB, consumer encoder barrier
// (Dispatch -> Dispatch, Device|ResourceAlias); otherwise two CBs ordered by CPU completion wait.
static void case_g(Lay *L, int dir, int sameCB, uint32_t seed) {
  char cs[64];
  snprintf(cs, sizeof cs, "g_%s_%s", dir ? "win2tex" : "tex2win", sameCB ? "barrier" : "sepCB");
  if (skip_wedged(cs)) return;
  if (!L->ok) { rep(cs, ST_FAIL, "layout unavailable"); return; }
  size_t n = nwords(L, L->f->comps);
  uint32_t *e = malloc(n * 4);
  gen(L, seed, e);
  memcpy(srcp(0), e, n * 4);
  fill_sentinels(L);
  memset(G.out.contents, 0xEE, OUT_SLICE);
  SLTSubmit *s1 = [SLTSubmit new], *s2 = sameCB ? s1 : [SLTSubmit new];
  id<MTL4CommandBuffer> cb1 = begin_cb(s1);
  id<MTL4ComputeCommandEncoder> pe = cb1 ? [cb1 computeCommandEncoder] : nil;
  if (!pe) { rep(cs, ST_FAIL, "producer encoder creation failed"); free(e); return; }
  uint64_t pa = prm(L, L->f->comps, 0);
  if (!dir) { bind_tex(0, L->bits); bind_buf(0, G.src, 0); bind_addr(1, pa); disp(pe, G.wr_u, L->w, L->h); }
  else { bind_addr(0, win_addr(L)); bind_addr(1, pa); bind_buf(2, G.src, 0); disp(pe, G.wr_win, L->w, L->h); }
  [pe endEncoding];
  id<MTL4CommandBuffer> cb2 = cb1;
  if (!sameCB) {
    [cb1 endCommandBuffer];
    if (run1(s1, 0, cs)) { free(e); return; }
    cb2 = begin_cb(s2);
  }
  id<MTL4ComputeCommandEncoder> ce = cb2 ? [cb2 computeCommandEncoder] : nil;
  if (!ce) { rep(cs, ST_FAIL, "consumer encoder creation failed"); if (sameCB && cb1) [cb1 endCommandBuffer]; free(e); return; }
  [ce barrierAfterQueueStages:MTLStageDispatch beforeStages:MTLStageDispatch
            visibilityOptions:MTL4VisibilityOptionDevice | MTL4VisibilityOptionResourceAlias];
  if (!dir) { bind_addr(0, win_addr(L)); bind_addr(1, pa); bind_buf(2, G.out, 0); disp(ce, G.rd_win, L->w, L->h); }
  else { bind_tex(0, L->bits); bind_buf(0, G.out, 0); bind_addr(1, pa); disp(ce, G.rd_u, L->w, L->h); }
  [ce endEncoding];
  [cb2 endCommandBuffer];
  if (run1(s2, 0, cs)) { free(e); return; }
  Cmp ro = {0}, rd = {0};
  check_out(outp(0), e, n, 0, L->f->cb, &ro);
  check_dense(L, e, 0, &rd);
  Cmp all = {0};
  all.bad = ro.bad + rd.bad;
  all.clob = rd.clob;
  cadd(&all, " gpu_readback:%s dense:%s", ro.d, rd.d);
  verdict(cs, L, &all, dir ? "sparse-window buffer write -> linear texture read" : "linear texture write -> sparse-window buffer read");
  free(e);
}

// case h: texture directly on the sparse window (INFO)
static void case_h(Lay *L) {
  const char *cs = "h_sparse_window_texture";
  if (G.wedged) { rep(cs, ST_INFO, "skipped: earlier GPU timeout"); return; }
  if (getenv("SLT_SKIP_SPARSE_TEX")) { rep(cs, ST_INFO, "skipped by SLT_SKIP_SPARSE_TEX"); return; }
  if (!G.win || !L->ok) { rep(cs, ST_INFO, "window/layout unavailable"); return; }
  size_t woff = (size_t)WIN_TILE0 * PAGE + L->off % PAGE;
  printf("[SLT] %-28s INFO attempting [window newTextureWithDescriptor:R32Uint %ux%u Private offset:0x%zx bytesPerRow:%u]\n", cs,
         L->w, L->h, woff, L->pitch);
  fflush(stdout);
  MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Uint width:L->w height:L->h mipmapped:NO];
  td.storageMode = MTLStorageModePrivate;
  td.hazardTrackingMode = MTLHazardTrackingModeUntracked;
  td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
  id<MTLTexture> t = [G.win newTextureWithDescriptor:td offset:woff bytesPerRow:L->pitch];
  if (!t) { rep(cs, ST_INFO, "capability rejected: newTextureWithDescriptor on the placement-sparse window returned nil (no NSError API)"); return; }
  rep(cs, ST_INFO, "returned a texture: buffer=%s bufferOffset=0x%lx bufferBytesPerRow=%lu; trying write + window read",
      t.buffer == G.win ? "window" : "OTHER", (unsigned long)t.bufferOffset, (unsigned long)t.bufferBytesPerRow);
  Lay V = *L;  // same footprint, R32Uint
  V.f = &F_R32U;
  size_t n = nwords(&V, 1);
  uint32_t *e = malloc(n * 4);
  gen(&V, 777, e);
  memcpy(srcp(0), e, n * 4);
  fill_sentinels(&V);
  memset(G.out.contents, 0xEE, OUT_SLICE);
  SLTSubmit *s = [SLTSubmit new];
  id<MTL4CommandBuffer> cb = begin_cb(s);
  id<MTL4ComputeCommandEncoder> ce = cb ? [cb computeCommandEncoder] : nil;
  if (!ce) { rep(cs, ST_INFO, "command buffer/encoder creation failed"); free(e); return; }
  uint64_t pa = prm(&V, 1, 0);
  bind_tex(0, t); bind_buf(0, G.src, 0); bind_addr(1, pa);
  disp(ce, G.wr_u, V.w, V.h);
  [ce barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch
              visibilityOptions:MTL4VisibilityOptionDevice | MTL4VisibilityOptionResourceAlias];
  bind_addr(0, win_addr(&V)); bind_buf(2, G.out, 0);
  disp(ce, G.rd_win, V.w, V.h);
  [ce endEncoding];
  [cb endCommandBuffer];
  commit_cb(s, 0, 0, 0);
  if (![G.done[0] waitUntilSignaledValue:s.val timeoutMS:TIMEOUT_MS]) {
    rep(cs, ST_INFO, "GPU timeout (%d ms) using the window texture", TIMEOUT_MS);
    G.wedged = 1;
    free(e);
    return;
  }
  (void)dispatch_semaphore_wait(s.sem, dispatch_time(DISPATCH_TIME_NOW, 2000 * NSEC_PER_MSEC));
  Cmp ro = {0}, rd = {0};
  check_out(outp(0), e, n, 0, 4, &ro);
  check_dense(&V, e, 0, &rd);
  rep(cs, ST_INFO, "gpu_error=%s window_read bad=%zu dense bad=%zu clobbered=%zu (pitch-linear interpretation %s)%s%s",
      s.err ? s.err.UTF8String : "none", ro.bad, rd.bad, rd.clob, (!ro.bad && !rd.bad && !rd.clob) ? "HOLDS" : "does NOT hold",
      ro.d, rd.d);
  free(e);
}

// setup / teardown
static id<MTLComputePipelineState> cpso(id<MTLLibrary> lib, NSString *name) {
  NSError *err = nil;
  id<MTLFunction> fn = [lib newFunctionWithName:name];
  id<MTLComputePipelineState> p = fn ? [G.dev newComputePipelineStateWithFunction:fn error:&err] : nil;
  if (!p) rep("setup_pipeline", ST_FAIL, "%s: %s", name.UTF8String, fn ? errs(err) : "function missing");
  return p;
}
static id<MTLRenderPipelineState> rpso(id<MTLLibrary> lib, NSString *fs, MTLPixelFormat fmt) {
  NSError *err = nil;
  MTLRenderPipelineDescriptor *rd = [MTLRenderPipelineDescriptor new];
  rd.vertexFunction = [lib newFunctionWithName:@"vs_full"];
  rd.fragmentFunction = [lib newFunctionWithName:fs];
  rd.colorAttachments[0].pixelFormat = fmt;
  id<MTLRenderPipelineState> p = (rd.vertexFunction && rd.fragmentFunction) ? [G.dev newRenderPipelineStateWithDescriptor:rd error:&err] : nil;
  if (!p) rep("setup_pipeline", ST_FAIL, "%s: %s", fs.UTF8String, errs(err));
  return p;
}
static id<MTLBuffer> sbuf(size_t len, const char *what) {
  id<MTLBuffer> b = [G.dev newBufferWithLength:len options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked];
  if (!b) rep("setup_buffer", ST_FAIL, "%s (%zu bytes) returned nil", what, len);
  return b;
}
static int setup(void) {
  NSError *err = nil;
  for (int i = 0; i < 2; i++) {
    G.q[i] = [G.dev newMTL4CommandQueue];
    G.done[i] = [G.dev newSharedEvent];
    if (!G.q[i] || !G.done[i]) { rep("setup_queues", ST_FAIL, "MTL4 queue/event %d creation failed", i); return 0; }
  }
  G.xev = [G.dev newSharedEvent];
  G.rs = [G.dev newResidencySetWithDescriptor:[MTLResidencySetDescriptor new] error:&err];
  if (!G.xev || !G.rs) { rep("setup_queues", ST_FAIL, "event/residency set creation failed: %s", errs(err)); return 0; }
  // Exactly mem.m heapOf() + make(): one 16 MiB placement heap, one dense buffer over all of it at offset 0.
  MTLHeapDescriptor *hd = [MTLHeapDescriptor new];
  hd.type = MTLHeapTypePlacement;
  hd.storageMode = MTLStorageModeShared;
  hd.hazardTrackingMode = MTLHazardTrackingModeUntracked;
  hd.size = (NSUInteger)EXT_PAGES * PAGE;
  hd.maxCompatiblePlacementSparsePageSize = MTLSparsePageSize64;
  G.heap = [G.dev newHeapWithDescriptor:hd];
  G.dense = G.heap ? [G.heap newBufferWithLength:(NSUInteger)EXT_PAGES * PAGE
                                         options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked
                                          offset:0] : nil;
  G.base = (uint8_t *)G.dense.contents;
  if (!G.heap || !G.dense || !G.base) { rep("setup_extent", ST_FAIL, "heap=%p dense=%p", (__bridge void *)G.heap, (__bridge void *)G.dense); return 0; }
  memset(G.base, 0xA5, (size_t)EXT_PAGES * PAGE);
  rep("setup_extent", ST_PASS, "placement heap %u MiB (Shared, Untracked, sparse page 64 KiB) + dense buffer at offset 0, contents=%p",
      (unsigned)((size_t)EXT_PAGES * PAGE >> 20), (void *)G.base);
  G.win = [G.dev newBufferWithLength:WIN_BYTES options:MTLResourceStorageModePrivate | MTLResourceHazardTrackingModeUntracked
             placementSparsePageSize:MTLSparsePageSize64];
  if (!G.win || G.win.sparseBufferTier < MTLBufferSparseTier1) {
    rep("setup_window", ST_FAIL, "placement-sparse window (%u MiB) unavailable (tier=%ld)", WIN_BYTES >> 20, G.win ? (long)G.win.sparseBufferTier : -1L);
    G.win = nil;
  } else {
    rep("setup_window", ST_PASS, "private placement-sparse window %u MiB, tier=%ld", WIN_BYTES >> 20, (long)G.win.sparseBufferTier);
  }
  G.out = sbuf(OUT_BYTES, "out");
  G.src = sbuf(SRC_BYTES, "src");
  G.prm = sbuf(PRM_BYTES, "params");
  G.arg = sbuf(ARG_BYTES, "argbuf");
  if (!G.out || !G.src || !G.prm || !G.arg) return 0;
  MTL4ArgumentTableDescriptor *ad = [MTL4ArgumentTableDescriptor new];
  ad.maxBufferBindCount = 4;
  ad.maxTextureBindCount = 4;
  ad.initializeBindings = YES;
  G.at = [G.dev newArgumentTableWithDescriptor:ad error:&err];
  if (!G.at) { rep("setup_argtable", ST_FAIL, "%s", errs(err)); return 0; }
  MTLCompileOptions *co = [MTLCompileOptions new];
  co.mathMode = MTLMathModeSafe;
  id<MTLLibrary> lib = [G.dev newLibraryWithSource:@(kMSL) options:co error:&err];
  if (!lib) { rep("setup_library", ST_FAIL, "%s", errs(err)); return 0; }
  G.rd_u = cpso(lib, @"rd_u"); G.rd_f = cpso(lib, @"rd_f"); G.rd_h = cpso(lib, @"rd_h");
  G.wr_u = cpso(lib, @"wr_u"); G.wr_f = cpso(lib, @"wr_f"); G.wr_h = cpso(lib, @"wr_h");
  G.rd_bind = cpso(lib, @"rd_bind"); G.cp_u = cpso(lib, @"cp_u"); G.rd_win = cpso(lib, @"rd_win"); G.wr_win = cpso(lib, @"wr_win");
  G.rp_r32f = rpso(lib, @"fs_r32f", MTLPixelFormatR32Float);
  G.rp_rg16u = rpso(lib, @"fs_rg16u", MTLPixelFormatRG16Uint);
  if (!G.rd_u || !G.rd_f || !G.rd_h || !G.wr_u || !G.wr_f || !G.wr_h || !G.rd_bind || !G.cp_u || !G.rd_win || !G.wr_win) return 0;
  // Residency as in production: the extent heap (covers dense and every texture/view on it), the window, scratch, pipelines.
  [G.rs addAllocation:G.heap];
  if (G.win) [G.rs addAllocation:G.win];
  [G.rs addAllocation:G.out]; [G.rs addAllocation:G.src]; [G.rs addAllocation:G.prm]; [G.rs addAllocation:G.arg];
  id<MTLAllocation> ps[] = {G.rd_u, G.rd_f, G.rd_h, G.wr_u, G.wr_f, G.wr_h, G.rd_bind, G.cp_u, G.rd_win, G.wr_win};
  for (size_t i = 0; i < sizeof ps / sizeof ps[0]; i++) [G.rs addAllocation:ps[i]];
  if (G.rp_r32f) [G.rs addAllocation:G.rp_r32f];
  if (G.rp_rg16u) [G.rs addAllocation:G.rp_rg16u];
  [G.rs commit];
  for (int i = 0; i < 2; i++) [G.q[i] addResidencySet:G.rs];
  rep("setup_residency", ST_PASS, "residency set (%lu allocations) committed and added to HW0 and HW1", (unsigned long)G.rs.allocationCount);
  G.nextPage = 1;
  return 1;
}
// Unblock any cross-queue wait from the CPU and drain both queues so the process never exits with a blocked MTL4 queue.
static void drain(void) {
  if (G.xev) G.xev.signaledValue = G.xval + 1000;
  for (int i = 0; i < 2; i++) {
    if (!G.q[i]) continue;
    uint64_t v = ++G.doneVal[i];
    [G.q[i] signalEvent:G.done[i] value:v];
    if (![G.done[i] waitUntilSignaledValue:v timeoutMS:TIMEOUT_MS])
      rep("teardown_drain", ST_FAIL, "HW%d did not drain within %d ms", i, TIMEOUT_MS);
    if (G.rs) [G.q[i] removeResidencySet:G.rs];
  }
}

int main(void) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  @autoreleasepool {
    G.dev = MTLCreateSystemDefaultDevice();
    if (!G.dev || ![G.dev supportsFamily:MTLGPUFamilyMetal4]) {
      printf("[SLT] %-28s INFO no Metal 4 device (%s); exit 77\n", "device", G.dev ? G.dev.name.UTF8String : "none");
      return 77;
    }
    rep("device", ST_INFO, "%s", G.dev.name.UTF8String);

    // case 1: alignment queries
    const Fmt *fl[] = {&F_R16F, &F_R32F, &F_RG32F, &F_RGBA32F, &F_RG16U, &F_R32U};
    for (size_t i = 0; i < sizeof fl / sizeof fl[0]; i++)
      rep("align_query", ST_INFO, "%-12s minimumLinearTextureAlignment=%lu minimumTextureBufferAlignment=%lu", fl[i]->name,
          (unsigned long)lin_align(fl[i]->fmt), (unsigned long)[G.dev minimumTextureBufferAlignmentForPixelFormat:fl[i]->fmt]);

    if (!setup()) {
      drain();
      printf("[SLT] SUMMARY pass=%d fail=%d info=%d (setup failed)\n", g_pass, g_fail, g_info);
      return 1;
    }

    // case 2: live guest layouts, each in its own page range of the one dense buffer
    Lay gl[] = {
        {"R32F_256x256_p1024_1a00", &F_R32F, 256, 256, 1024, 0x1a00, U_RW, 0, 0, nil, nil},
        {"R16F_256x256_p512_1a00", &F_R16F, 256, 256, 512, 0x1a00, U_RW, 0, 0, nil, nil},
        {"RG32F_64x64_p512_9a00", &F_RG32F, 64, 64, 512, 0x9a00, U_RW, 0, 0, nil, nil},
        {"RG16U_128x128_p512_1a00", &F_RG16U, 128, 128, 512, 0x1a00, U_RW, 0, 0, nil, nil},
        {"RGBA32F_1x1_p256_fd00", &F_RGBA32F, 1, 1, 256, 0xfd00, U_RW, 0, 0, nil, nil},
        {"R32U_4x4_p256_0000", &F_R32U, 4, 4, 256, 0x0000, U_RW, 0, 0, nil, nil},
    };
    const unsigned ngl = sizeof gl / sizeof gl[0];
    for (unsigned i = 0; i < ngl; i++) {
      if (gl[i].inpage < GUARD) G.nextPage++;  // keep the 4 KiB lower guard inside a page no other layout uses
      create_lay(&gl[i], 0, 1);
    }

    // case a / b
    for (unsigned i = 0; i < ngl; i++) case_a(&gl[i], 10 + i);
    for (unsigned i = 0; i < ngl; i++) case_b(&gl[i], 30 + i);

    // case c: render targets (guest layouts + a padded, partial-tile one)
    Lay rt[] = {
        {"RT_R32F_256x256_p1024_1a00", &F_R32F, 256, 256, 1024, 0x1a00, U_RW | MTLTextureUsageRenderTarget, 0, 0, nil, nil},
        {"RT_R32F_200x100_p1024_9a00", &F_R32F, 200, 100, 1024, 0x9a00, U_RW | MTLTextureUsageRenderTarget, 0, 0, nil, nil},
        {"RT_RG16U_128x128_p512_1a00", &F_RG16U, 128, 128, 512, 0x1a00, U_RW | MTLTextureUsageRenderTarget, 0, 0, nil, nil},
    };
    MTLScissorRect sc[] = {{32, 48, 100, 70}, {13, 7, 150, 60}, {5, 9, 64, 100}};
    for (unsigned i = 0; i < 3; i++) { create_lay(&rt[i], 0, 1); case_c(&rt[i], sc[i]); }

    // case d: cross-queue, both directions
    Lay dx = {"D_X_R32F_256x256_p1024_1a00", &F_R32F, 256, 256, 1024, 0x1a00, U_RW, 0, 0, nil, nil};
    Lay dy = {"D_Y_R32F_256x256_p1024_fd00", &F_R32F, 256, 256, 1024, 0xfd00, U_RW, 0, 0, nil, nil};
    create_lay(&dx, 0, 1);
    create_lay(&dy, 0, 1);
    case_d(&dx, &dy, 0, 200);
    case_d(&dx, &dy, 1, 201);

    // case e: pixel-format views on the float guest layouts, swizzle (INFO)
    for (unsigned i = 0; i < ngl; i++)
      if (gl[i].f->isFloat) case_e_pfv(&gl[i], 300 + i);
    case_e_swizzle(&gl[2], 320);

    // case f: adjacent textures sharing dense, 4 KiB sentinel gaps, padded rows, a 16-bit odd-width texture
    Lay fa[] = {
        {"FA_R32U_200x64_p1024", &F_R32U, 200, 64, 1024, 0x1a00, U_RW, 0, 0, nil, nil},
        {"FB_RG32F_64x64_p768", &F_RG32F, 64, 64, 768, 0, U_RW, 0, 0, nil, nil},
        {"FC_R16F_99x10_p256", &F_R16F, 99, 10, 256, 0, U_RW, 0, 0, nil, nil},
    };
    G.nextPage++;
    create_lay(&fa[0], 0, 1);
    for (unsigned i = 1; i < 3; i++) {
      size_t o = fa[i - 1].off + (size_t)fa[i - 1].h * fa[i - 1].pitch + GUARD;
      o = (o + 255) & ~(size_t)255;
      create_lay(&fa[i], o, 1);
    }
    case_f(fa, 3);

    // case g: dense linear texture <-> placement-sparse window aliasing
    G.nextPage++;
    Lay gw = {"G_R32F_256x256_p1024_1a00", &F_R32F, 256, 256, 1024, 0x1a00, U_RW, 0, 0, nil, nil};
    create_lay(&gw, 0, 1);
    int mapped = gw.ok && map_window(&gw);
    for (int dir = 0; dir < 2; dir++)
      for (int same = 0; same < 2; same++) {
        if (mapped) case_g(&gw, dir, same, 400 + (uint32_t)(dir * 2 + same));
        else rep(dir ? "g_win2tex" : "g_tex2win", ST_FAIL, "window mapping unavailable");
      }

    // case e (atomics): last mandatory case, since an unsupported combination may trip the debug layer
    G.nextPage++;
    Lay at = {"AT_R32U_64x64_p256_9a00", &F_R32U, 64, 64, 256, 0x9a00,
              MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageShaderAtomic, 0, 0, nil, nil};
    case_e_atomic(&at);

    printf("[SLT] SUMMARY pass=%d fail=%d info=%d (before informational case h)\n", g_pass, g_fail, g_info);
    fflush(stdout);

    // case h: informational probe of a texture directly on the placement-sparse window
    if (mapped) case_h(&gw);
    else rep("h_sparse_window_texture", ST_INFO, "skipped: window not mapped");
    if (G.win && mapped && !G.wedged) {
      size_t p0 = gw.off / PAGE, p1 = (gw.off + (size_t)gw.h * gw.pitch - 1) / PAGE;
      MTL4UpdateSparseBufferMappingOperation op = {MTLSparseTextureMappingModeUnmap, NSMakeRange(WIN_TILE0, p1 - p0 + 1), 0};
      [G.q[0] updateBufferMappings:G.win heap:nil operations:&op count:1];
    }

    drain();
    printf("[SLT] SUMMARY pass=%d fail=%d info=%d -> %s\n", g_pass, g_fail, g_info, g_fail ? "FAIL" : "PASS");
    return g_fail ? 1 : 0;
  }
}
