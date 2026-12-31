// Textures in shared heaps give their storage back and get it again, through the real Mem + Tex + Exec.
// test_exec_places_gpu [own] own: with storage of their own instead of shared heaps
// XNATIVE_TM_DIRECT=1: with conversions that write the texture directly. Planted faults: tests/places/release_mutants.py.
// Refuses to open Metal unless XN_GPU_LEASE_HELD=1.
#import <Foundation/Foundation.h>
#include "xn_tm_direct.h"
#import <Metal/Metal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "mem.h"
#include "mem_limit.h"
#include "xn_ledger.h"
#include "tex.h"
#include "tex_internal.h"
#include "exec.h"
#include "exec_dev.h"

typedef struct {
  uint32_t row, mip, slice, is_array;
  float u, v;
  uint32_t pad0, pad1;
} SampleQuery;

typedef struct {
  uint64_t queries_va;
  uint64_t out_va;
  uint32_t count;
  uint32_t pad;
} SampleArgs;

typedef struct {
  float r, g, b, a;
} Float4;

// Mode-6 solid BC7 block (exact 7-bit RGB + 7-bit A, what tests/unit/views_sample.metal reads).
static void pack_bc7_solid(uint8_t blk[16], uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
  memset(blk, 0, 16);
  uint64_t lo = 0, hi = 0;
  uint32_t r7 = (uint32_t)(r >> 1) & 0x7Fu;
  uint32_t g7 = (uint32_t)(g >> 1) & 0x7Fu;
  uint32_t b7 = (uint32_t)(b >> 1) & 0x7Fu;
  uint32_t a7 = (uint32_t)(a >> 1) & 0x7Fu;
  lo |= (1ull << 6); // mode 6
  lo |= ((uint64_t)r7 << 7);
  lo |= ((uint64_t)r7 << 14);
  lo |= ((uint64_t)g7 << 21);
  lo |= ((uint64_t)g7 << 28);
  lo |= ((uint64_t)b7 << 35);
  lo |= ((uint64_t)b7 << 42);
  lo |= ((uint64_t)a7 << 49);
  lo |= ((uint64_t)a7 << 56);
  lo |= ((uint64_t)(a7 & 1u) << 63);
  hi |= (uint64_t)(a7 >> 1);
  memcpy(blk, &lo, 8);
  memcpy(blk + 8, &hi, 8);
}

typedef struct {
  id<MTLDevice> dev;
  Mem  *mem;
  Tex  *tex;
  Exec *exec;
  ExecHandle pipe;
  uint64_t io_va;       // 64 pages = 4 MiB upload/query/output scratch VA
  uint32_t io_pages[64];
  uint64_t tex_va;      // 32 pages = 2 MiB VA for L7 Tex test
  uint32_t tex_pages[32];
  uint32_t io_gpu_npages;
  uint32_t tex_gpu_npages;
  uint32_t next_row;
  _Atomic uint32_t faults;
  char last_fault[256];
} Ctx;

static Exec *g_limit_exec;
static int limit_idle(uint64_t ns) { return execWaitIdleNoFault(g_limit_exec, ns) || execIsDead(g_limit_exec); }   // for the memory limit

static void on_ended(void *raw, uint64_t ticket, int failed) {
  Ctx *c = (Ctx *)raw;
  if (failed) atomic_fetch_add(&c->faults, 1u);
  if (c->tex) {
    GpuConvertJob jobs[64];
    for (;;) {
      uint32_t n = texEnded(c->tex, ticket, jobs, 64);
      if (!n) break;
      execConvert(c->exec, jobs, n);
    }
  }
}

static void on_fault(void *raw, const char *name, const char *detail) {
  Ctx *c = (Ctx *)raw;
  atomic_fetch_add(&c->faults, 1u);
  snprintf(c->last_fault, sizeof c->last_fault, "%s: %s", name ? name : "?", detail ? detail : "");
}

static uint32_t on_mapped(void *raw, uint64_t va, const uint32_t *pages, uint32_t n,
                          GpuConvertJob *jobs, uint32_t max) {
  Ctx *c = (Ctx *)raw;
  return c->tex ? texMapped(c->tex, va, pages, n, jobs, max) : 0u;
}

static uint64_t on_tex_run(void *raw, const GpuConvertJob *jobs, uint32_t n) {
  Ctx *c = (Ctx *)raw;
  return execConvertSync(c->exec, jobs, n);
}

static void on_tex_gone(void *raw, uint32_t h, uint32_t st, uint64_t after) {
  Ctx *c = (Ctx *)raw;
  if (h) execRelease(c->exec, h, after);
  if (st) execRelease(c->exec, st, after);
}

static BOOL guest_write(Ctx *c, uint64_t va, const void *src, size_t len) {
  uint64_t bad = 0;
  void *p = memHostBegin(c->mem, va, len, MEM_W, &bad);
  if (!p) return NO;
  memcpy(p, src, len);
  memHostEnd(c->mem, va, len);
  return YES;
}

static BOOL guest_read(Ctx *c, uint64_t va, void *dst, size_t len) {
  uint64_t bad = 0;
  void *p = memHostBegin(c->mem, va, len, MEM_R, &bad);
  if (!p) return NO;
  memcpy(dst, p, len);
  memHostEnd(c->mem, va, len);
  return YES;
}

static BOOL gpu_map_pages(Ctx *c, uint64_t va, const uint32_t *pages, uint32_t n) {
  ExecOp op = {EXEC_OP_MAP, 0};
  ExecMap mp = {.va = va, .first_page = 0, .pages = n};
  ExecStream s = {.version = EXEC_VERSION, .nops = 1, .ops = &op, .nmaps = 1, .maps = &mp,
                  .npage_list = n, .page_list = pages};
  memLimitCheck();
  if (!execSubmit(c->exec, 0, &s)) return NO;
  execDrain(c->exec);
  return atomic_load(&c->faults) == 0u;
}

// Force a minimal real ticket commit + drain (what is dropped goes with it).
static BOOL run_ticket(Ctx *c) {
  uint64_t lbl_va = c->io_va + 63ull * MEM_PAGE;
  ExecOp op = {EXEC_OP_LABEL, 0};
  ExecLabel lb = {.va = lbl_va, .value = 1u, .bytes = 4u, .clock = 0u};
  ExecStream s = {.version = EXEC_VERSION, .nops = 1, .ops = &op, .nlabels = 1, .labels = &lb};
  memLimitCheck();
  if (!execSubmit(c->exec, 0, &s)) return NO;
  execDrain(c->exec);
  return atomic_load(&c->faults) == 0u;
}

static BOOL run_samples(Ctx *c, const SampleQuery *qs, uint32_t count, Float4 *out) {
  uint64_t q_va = c->io_va + 50ull * MEM_PAGE;
  uint64_t o_va = c->io_va + 52ull * MEM_PAGE;
  if (!guest_write(c, q_va, qs, (size_t)count * sizeof *qs)) return NO;
  uint8_t poison[1024];
  memset(poison, 0xCC, sizeof poison);
  if ((size_t)count * sizeof(Float4) > sizeof poison) return NO;
  if (!guest_write(c, o_va, poison, (size_t)count * sizeof(Float4))) return NO;

  SampleArgs args = {.queries_va = q_va, .out_va = o_va, .count = count, .pad = 0};
  ExecBind bind = {.compute = {.user_at = 0, .user_words = sizeof(args) / 4u}};
  ExecDispatch disp = {.pipeline = c->pipe, .flags = 0, .bind = 0, .count = {(count + 63u) / 64u, 1, 1}};
  ExecOp op = {EXEC_OP_DISPATCH, 0};
  ExecStream s = {
    .version = EXEC_VERSION,
    .nops = 1, .ops = &op,
    .ndispatches = 1, .dispatches = &disp,
    .nbinds = 1, .binds = &bind,
    .upload = (const uint8_t *)&args, .upload_bytes = sizeof(args),
  };
  memLimitCheck();
  if (!execSubmit(c->exec, 0, &s)) return NO;
  execDrain(c->exec);
  if (atomic_load(&c->faults) != 0u) return NO;
  return guest_read(c, o_va, out, (size_t)count * sizeof *out);
}

static NSData *load_metallib(const char *argv0) {
  NSData *d = [NSData dataWithContentsOfFile:@"build/views_sample.metallib"];
  if (d) return d;
  if (argv0) {
    NSString *dir = [@(argv0) stringByDeletingLastPathComponent];
    d = [NSData dataWithContentsOfFile:[dir stringByAppendingPathComponent:@"views_sample.metallib"]];
  }
  return d;
}

// places: textures in shared heaps; their storage goes and comes back (src/exec/xn_places.h)
// Nothing names a texture that is released here, and all work has ended, as execStorageRelease demands. After it the rows must
// show the stand-in (0), and a texture made in the same place must not show through them.
static BOOL places_direct;   // XNATIVE_TM_DIRECT=1: the jobs say "a part", so that they do not go the short way of whole linear textures
static BOOL fill(Ctx *c, ExecHandle h, int bc, const uint8_t px[16]) {   // 64x64 pixels, rows of 256 bytes, all of it
  static uint8_t data[16384];
  const uint32_t el = bc ? 16u : 4u, w = bc ? 16u : 64u, n = w * w * el;
  for (uint32_t i = 0; i < w * w; i++) memcpy(data + i * el, px, el);
  if (!guest_write(c, c->io_va, data, n)) return NO;
  const GpuConvertJob j = {.kernel = bc ? 4u : 2u, .texture = h, .va = c->io_va, .bytes = n,
                           .param = {255u | (8u << 8) | (bc ? 4u : 6u) << 13, 1, 0, 0, 0, (bc ? 16u : 0u) | !places_direct, 0, w | (w << 16)}};   // as tex_layout.c makes them
  memLimitCheck();
  execConvertSync(c->exec, &j, 1);
  return !atomic_load(&c->faults);
}
static BOOL sees(Ctx *c, int bc, const uint32_t *rows, uint32_t n, int red, int green, const char *when) {
  SampleQuery q[4];
  Float4 o[4];
  BOOL ok = YES;
  for (uint32_t i = 0; i < n; i++) q[i] = (SampleQuery){rows[i], 0, 0, 0, 0.5f, 0.5f, 0, 0};
  if (!run_samples(c, q, n, o)) { fprintf(stderr, "FAIL [places] %s: sample: %s\n", when, c->last_fault); return NO; }
  for (uint32_t i = 0; i < n; i++)
    if ((o[i].r > 0.7f) != red || (o[i].g > 0.7f) != green) {
      fprintf(stderr, "FAIL [places] %s, %s: row %u (%u of %u asked) shows %.3f %.3f %.3f %.3f, wanted red %d green %d\n", bc ? "BC7" : "RGBA8", when,
              rows[i], i + 1, n, o[i].r, o[i].g, o[i].b, o[i].a, red, green);
      ok = NO;
    }
  return ok;
}
static BOOL places_down_to(Ctx *c, uint64_t n) {   // the places of textures that are gone come back once their work has ended
  ExecPlacesStats s = {0};
  for (int i = 0; i < 400; i++) {
    if (!run_ticket(c)) return NO;
    execPlacesLook(c->exec);
    (void)execPlacesStats(c->exec, &s);
    if (s.places == n) return YES;
    usleep(5000);
  }
  fprintf(stderr, "FAIL [places] %llu places in use, wanted %llu\n", (unsigned long long)s.places, (unsigned long long)n);
  return NO;
}
static BOOL places_phase(Ctx *c, int own) {   // own: the same with storage of their own, as without shared heaps
#define NEED(x) do { if (!(x)) { fprintf(stderr, "FAIL [places] line %d: %s (%s)\n", __LINE__, #x, c->last_fault); return NO; } } while (0)
  NEED(own || execPlacesStart(c->exec));
  const char *direct = getenv("XNATIVE_TM_DIRECT");
  places_direct = !own && direct && atoi(direct) == 1;
  for (int i = 0; places_direct && i < 5000 && xnTmDirectState() == XN_TMD_STATE_CHECKING; i++) usleep(1000);
  NEED(!places_direct || xnTmDirectState() == XN_TMD_STATE_ON);
  for (int bc = 1; bc >= 0; bc--) {
    uint8_t red[16] = {255, 0, 0, 255}, green[16] = {0, 255, 0, 255};
    if (bc) { pack_bc7_solid(red, 254, 0, 0, 254); pack_bc7_solid(green, 0, 254, 0, 254); }
    const uint32_t w = 64;
    const ExecTextureDesc td = {.format = bc ? MTLPixelFormatBC7_RGBAUnorm : MTLPixelFormatRGBA8Unorm, .type = MTLTextureType2D,
                                .usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView, .width = w, .height = w, .depth = 1, .levels = 1, .slices = 1, .samples = 1};
    ExecPlacesStats s0, s;
    (void)execPlacesStats(c->exec, &s0);
    ExecHandle a = execTextureLazy(c->exec, &td), b = execTextureLazy(c->exec, &td);
    NEED(a && b);
    execTexturePlace(a); execTexturePlace(b);
    ExecHandle v = execTextureView(c->exec, a, bc ? MTLPixelFormatBC7_RGBAUnorm_sRGB : MTLPixelFormatRGBA8Unorm_sRGB, 0, 1, 0, 1);
    const uint32_t rows[3] = {c->next_row, c->next_row + 1, c->next_row + 2}, rb = c->next_row + 3;
    c->next_row += 4;
    // Plain, a view, and a row with channels chosen by hand: it gets a Metal view of its own.
    NEED(v && execViewRow(c->exec, rows[0], 1, a, 0, 0, 0) && execViewRow(c->exec, rows[1], 1, v, 0, 0, 0) &&
         execViewRow(c->exec, rows[2], 1, a, 0, 0, 4u | 5u << 3 | 4u << 6 | 1u << 9) && execViewRow(c->exec, rb, 1, b, 0, 0, 0));
    NEED(fill(c, a, bc, red));
    if (!sees(c, bc, rows, 3, 1, 0, "filled")) return NO;
    (void)execPlacesStats(c->exec, &s);
    NEED(own || s.places == s0.places + 1);
    const NSUInteger at = ((__bridge id<MTLTexture>)execObject(a)->object).heapOffset;
    NEED(own || ((__bridge id<MTLTexture>)execObject(a)->object).heap);
    execDrain(c->exec);
    // Held until the rows were looked at: a row that is forgotten then shows red out of memory that is still there and listed.
    __attribute__((objc_precise_lifetime)) id<MTLTexture> keep = (__bridge id<MTLTexture>)execObject(a)->object, keep_view = (__bridge id<MTLTexture>)execObject(v)->object;
    // Refused while a ticket or an async present may still read it. Both are only pretended.
    ExecObject *oa = execObject(a);
    const uint64_t used = atomic_exchange(&oa->last_used_ticket, UINT64_MAX);
    const int early_t = execStorageRelease(c->exec, a);
    atomic_store(&oa->last_used_ticket, used);
    NEED(!early_t);
    const uint64_t read = atomic_exchange(&oa->p2_read_ev, 1ull << 40);
    const int early_p = execStorageRelease(c->exec, a);
    atomic_store(&oa->p2_read_ev, read);
    NEED(!early_p);
    int gone = 0;
    for (int i = 0; i < 200 && !(gone = execStorageRelease(c->exec, a)); i++) usleep(1000);
    NEED(gone && execTextureIsLazy(a));
    if (!sees(c, bc, rows, 3, 0, 0, "released")) return NO;
    (void)execPlacesStats(c->exec, &s);
    NEED(keep && keep_view && (own || s.places == s0.places + 1));
    keep = nil; keep_view = nil;
    NEED(places_down_to(c, s0.places));
    NEED(fill(c, b, bc, green));
    NEED(own || ((__bridge id<MTLTexture>)execObject(b)->object).heapOffset == at);   // the same place
    if (!sees(c, bc, rows, 3, 0, 0, "place used by another") || !sees(c, bc, &rb, 1, 0, 1, "the other")) return NO;
    NEED(fill(c, a, bc, red));
    if (!sees(c, bc, rows, 3, 1, 0, "back") || !sees(c, bc, &rb, 1, 0, 1, "the other, later")) return NO;
    execReleaseAfterQueued(c->exec, v); execReleaseAfterQueued(c->exec, a); execReleaseAfterQueued(c->exec, b);
    execDrain(c->exec);
    // The row with channels of its own holds its Metal view, and that the place, until the row goes.
    NEED(own || places_down_to(c, s0.places + 1));
    (void)execPlacesStats(c->exec, &s);
    NEED(own || s.rows_alone == 1);
    for (uint32_t i = 0; i < 3; i++) execRowReleaseAfterQueued(c->exec, rows[i]);
    execRowReleaseAfterQueued(c->exec, rb);
    execDrain(c->exec);
    NEED(places_down_to(c, s0.places));   // nothing is left behind, and the next round starts from there
    (void)execPlacesStats(c->exec, &s);
    NEED(s.rows_alone == 0);
    NEED(xnLedgerVerify(memLedger(c->mem)) && !atomic_load(&c->faults));
    printf("[places] %s%s: filled, released, place used again, back: PASS\n", bc ? "BC7" : "RGBA8", own ? " in storage of its own" : "");
  }
  if (places_direct) {
    char line[512];
    xnTmDirectLine(line, sizeof line);
    printf("%s\n", line);
    NEED(!strstr(line, " direct=0/") && strstr(line, " copied=0/"));
  }
  return YES;
}

// exports of levels that are not there
// Guest memory is the only copy then, and it has to stay as it is, byte by byte. A missing level can keep the driver
// counting while it encodes, before anything of it reaches the GPU: so the wait has a limit, and the test ends itself.
static GpuConvertJob level_job(Ctx *c, ExecHandle h, uint32_t level, int back, int whole) {   // 16x16 blocks at the level's first corner
  return (GpuConvertJob){.kernel = 4u, .texture = h, .level = (uint16_t)level, .to_title = (uint16_t)back, .va = c->io_va, .bytes = 4096,
                         .param = {255u | (8u << 8) | 4u << 13, 1, 0, 0, 0, 16u | (uint32_t)whole, 0, 16u | (16u << 16)}};
}
static void on_done(void *ctx, uint64_t ticket) { atomic_store((_Atomic uint64_t *)ctx, ticket ? ticket : UINT64_MAX); }
static void export_in_time(Ctx *c, const GpuConvertJob *j, const ExecHDst *dst, const char *what) {
  static _Atomic uint64_t done;   // static: outlives a late call
  atomic_store(&done, 0);
  if (dst) execConvertHOnQueue(c->exec, UINT32_MAX, j, dst, 1, on_done, (void *)&done);
  else execConvertAsync(c->exec, j, 1, on_done, (void *)&done);
  for (int i = 0; i < 10000 && !atomic_load(&done); i++) usleep(1000);
  if (!atomic_load(&done)) {
    fprintf(stderr, "FAIL [levels] %s: the export was not encoded within 10 s\n", what);
    fflush(NULL);
    _exit(1);   // nothing is on the GPU: all before it was drained, and this never left the encoder
  }
  execDrain(c->exec);
}
static BOOL levels_phase(Ctx *c) {
  static uint8_t was[4096], now[4096];
  uint8_t red[16];
  pack_bc7_solid(red, 254, 0, 0, 254);
  uint8_t *ring = execHRing(c->exec, 1 << 20);
  NEED(ring);
  const ExecTextureDesc td = {.format = MTLPixelFormatBC7_RGBAUnorm, .type = MTLTextureType2D, .usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView,
                              .width = 1024, .height = 1024, .depth = 1, .levels = 11, .slices = 1, .samples = 1};
  // fill: the level that is converted first, 99 none. held: the first level the texture then has, UINT32_MAX no storage.
  static const struct { const char *what; uint32_t first, fill, back, held; int kept; } t[] = {
    {"a filled level", 3, 3, 3, 3, 0},
    {"never filled, level there", 3, 3, 4, 3, 1},
    {"level given back", 3, 3, 0, 3, 1},
    {"no storage, all levels named", 0, 99, 0, UINT32_MAX, 1},
    {"no storage, coarse levels named", 3, 99, 0, UINT32_MAX, 1},   // the size of a case that hung in the game
  };
  uint32_t bad = 0;
  for (uint32_t i = 0; i < sizeof t / sizeof *t; i++)
    for (int way = 0; way < 3; way++) {   // through scratch, straight from the texture, as the live check asks
      ExecHandle h = execTextureLazyByLevel(c->exec, &td);
      NEED(h);
      execTextureFirst(c->exec, h, t[i].first, 1);
      if (t[i].fill != 99) {
        for (uint32_t k = 0; k < 4096; k += 16) memcpy(was + k, red, 16);
        NEED(guest_write(c, c->io_va, was, 4096));
        const GpuConvertJob up = level_job(c, h, t[i].fill, 0, 0);
        execConvertSync(c->exec, &up, 1);
      }
      NEED(execTextureHeld(h) == t[i].held && !atomic_load(&c->faults));
      for (uint32_t k = 0; k < 4096; k++) was[k] = (uint8_t)(k * 7 + 3);
      NEED(guest_write(c, c->io_va, was, 4096));
      if (way == 2) memset(ring, 0, 8192);
      GpuConvertJob j = level_job(c, h, t[i].back, 1, way == 1);
      if (way == 2) j.src_kind = GPU_CONV_SRC_H;
      uint8_t left_out = 0;
      const ExecHDst dst = {.before_off = 0, .after_off = 4096, .left_out = &left_out};
      char what[96];
      snprintf(what, sizeof what, "%s, way %d", t[i].what, way);
      const uint32_t want_faults = t[i].kept && way != 2;
      for (int again = 0; again < 2; again++) export_in_time(c, &j, way == 2 ? &dst : NULL, what);
      NEED(guest_read(c, c->io_va, now, 4096));
      uint32_t diff = 0, red_blocks = 0;
      const uint8_t *got = way == 2 ? ring + 4096 : now;
      for (uint32_t k = 0; k < 4096; k++) diff += got[k] != was[k];
      for (uint32_t k = 0; k < 4096; k += 16) red_blocks += !memcmp(got + k, red, 16);
      if (way == 2 && (memcmp(now, was, 4096) || memcmp(ring, was, 4096))) { fprintf(stderr, "FAIL [levels] %s: the check changed guest memory\n", what); bad++; }
      if (left_out != (way == 2 && t[i].kept)) { fprintf(stderr, "FAIL [levels] %s: left_out %u\n", what, left_out); bad++; }
      if (t[i].kept ? diff != 0 : red_blocks != 256) {
        fprintf(stderr, "FAIL [levels] %s: %u of 4096 bytes changed, %u of 256 blocks are the texture's\n", what, diff, red_blocks); bad++;
      }
      if (execTextureHeld(h) != t[i].held) { fprintf(stderr, "FAIL [levels] %s: the export made storage, first level %u\n", what, execTextureHeld(h)); bad++; }
      const uint32_t faults = atomic_exchange(&c->faults, 0);
      if (faults != want_faults || (faults && !strstr(c->last_fault, "dead-conv-job"))) {   // two exports: named once
        fprintf(stderr, "FAIL [levels] %s: %u faults, wanted %u (%s)\n", what, faults, want_faults, c->last_fault); bad++;
      }
      execReleaseAfterQueued(c->exec, h);
      execDrain(c->exec);
    }
  // A copy does make storage, for an ordinary texture and for one that starts at a later level: in, and out to other guest memory.
  for (int by = 0; by < 2; by++) {
    ExecTextureDesc one = td;
    if (!by) one.width = one.height = 64, one.levels = 1;
    ExecHandle h = by ? execTextureLazyByLevel(c->exec, &one) : execTextureLazy(c->exec, &one);
    NEED(h);
    if (by) execTextureFirst(c->exec, h, 3, 1);
    else {   // an export makes none
      for (uint32_t k = 0; k < 4096; k++) was[k] = (uint8_t)(k * 5 + 1);
      NEED(guest_write(c, c->io_va, was, 4096));
      const GpuConvertJob j = level_job(c, h, 0, 1, 0);
      export_in_time(c, &j, NULL, "an ordinary texture without storage");
      NEED(guest_read(c, c->io_va, now, 4096));
      if (memcmp(was, now, 4096) || !execTextureIsLazy(h) || atomic_exchange(&c->faults, 0) != 1) { fprintf(stderr, "FAIL [levels] an ordinary texture without storage was exported\n"); bad++; }
    }
    for (uint32_t k = 0; k < 4096; k += 16) memcpy(was + k, red, 16);
    memset(now, 0x5A, 4096);
    NEED(guest_write(c, c->io_va, was, 4096) && guest_write(c, c->io_va + MEM_PAGE, now, 4096));
    ExecCopy cp[2] = {{.kind = EXEC_COPY_TO_TEXTURE, .to_texture = h, .from_va = c->io_va, .bytes = 4096, .row_bytes = 256, .size = {64, 64, 1}},
                      {.kind = EXEC_COPY_FROM_TEXTURE, .from_texture = h, .to_va = c->io_va + MEM_PAGE, .bytes = 4096, .row_bytes = 256, .size = {64, 64, 1}}};
    ExecOp op[2] = {{EXEC_OP_COPY, 0}, {EXEC_OP_COPY, 1}};
    for (int k = 0; k < 2; k++) {   // one after the other: no barrier needed
      ExecStream s = {.version = EXEC_VERSION, .nops = 1, .ops = &op[k], .ncopies = 2, .copies = cp};
      NEED(execSubmit(c->exec, 0, &s));
      execDrain(c->exec);
    }
    NEED(!atomic_load(&c->faults) && guest_read(c, c->io_va + MEM_PAGE, now, 4096));
    if (memcmp(was, now, 4096)) { fprintf(stderr, "FAIL [levels] a copy into a texture without storage (%s) was lost\n", by ? "by level" : "ordinary"); bad++; }
    execReleaseAfterQueued(c->exec, h);
    execDrain(c->exec);
  }
  if (bad) return NO;
  printf("[levels] 5 cases, 3 ways, and copies: PASS\n");
  return YES;
}
#undef NEED

static int test_main(int argc, char **argv) {
  int own = 0;
  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "own") == 0) own = 1;
    else { fprintf(stderr, "usage: test_exec_places_gpu [own]\n"); return 2; }
  }
  const char *lease = getenv("XN_GPU_LEASE_HELD");
  if (!lease || strcmp(lease, "1") != 0) {
    fprintf(stderr, "test_exec_places_gpu REFUSED: XN_GPU_LEASE_HELD=1 required (run via ./xn gpu)\n");
    return 2;
  }

  int rc = 0;
  uint64_t alloc_start = 0;
  id<MTLDevice> dev = nil;

  @autoreleasepool {
    dev = MTLCreateSystemDefaultDevice();
    if (!dev || ![dev supportsFamily:MTLGPUFamilyMetal4]) {
      fprintf(stderr, "test_exec_places_gpu: Metal 4 required\n");
      return 77;
    }
    alloc_start = (uint64_t)[dev currentAllocatedSize];
    memLimitStart(dev, 3072);

    NSData *lib = load_metallib(argc > 0 ? argv[0] : NULL);
    if (!lib) {
      fprintf(stderr, "FAIL: cannot load build/views_sample.metallib\n");
      return 1;
    }

    Ctx c = {0};
    c.dev = dev;
    c.next_row = 1;
    MemErr me = MEM_OK;
    // XN_TEST_DETACHED=1: the residency mode the game flies (with XNATIVE_RESID_ATTACH=1: plus the lists on the queues).
    const char *detached = getenv("XN_TEST_DETACHED");
    c.mem = memCreateWithResidency((__bridge void *)dev, &me, detached && atoi(detached) != 0);
    if (!c.mem) { fprintf(stderr, "FAIL: memCreate (%d)\n", me); return 1; }
    memSetGpuFallback(c.mem, 1);

    if (memReserve(c.mem, 0, 64ull * MEM_PAGE, MEM_PAGE, MEM_LO, MEM_HI, &c.io_va) != MEM_OK ||
        memPages(c.mem, 64, 1, &c.io_pages[0]) != MEM_OK) {
      fprintf(stderr, "FAIL: reserve/alloc IO pages\n");
      memDestroy(c.mem);
      return 1;
    }
    for (uint32_t i = 1; i < 64; i++) c.io_pages[i] = c.io_pages[0] + i;
    if (memMap(c.mem, c.io_va, c.io_pages, 64, MEM_W) != MEM_OK) {
      fprintf(stderr, "FAIL: memMap IO pages\n");
      memDestroy(c.mem);
      return 1;
    }

    if (memReserve(c.mem, 0, 32ull * MEM_PAGE, MEM_PAGE, MEM_LO, MEM_HI, &c.tex_va) != MEM_OK ||
        memPages(c.mem, 32, 1, &c.tex_pages[0]) != MEM_OK) {
      fprintf(stderr, "FAIL: reserve/alloc Tex pages\n");
      memDestroy(c.mem);
      return 1;
    }
    for (uint32_t i = 1; i < 32; i++) c.tex_pages[i] = c.tex_pages[0] + i;
    if (memMap(c.mem, c.tex_va, c.tex_pages, 32, MEM_W) != MEM_OK) {
      fprintf(stderr, "FAIL: memMap Tex pages\n");
      memDestroy(c.mem);
      return 1;
    }

    c.tex = texCreate(c.mem);
    ExecConfig ec = {.flags = EXEC_CHECK_FATAL, .queues = 2, .view_rows = 256, .sampler_rows = 16,
                     .ended = on_ended, .fault = on_fault, .mapped = on_mapped, .ctx = &c};
    ExecErr ee = EXEC_OK;
    c.exec = execCreate((__bridge void *)dev, c.mem, &ec, &ee);
    if (!c.tex || !c.exec) {
      fprintf(stderr, "FAIL: texCreate/execCreate (%d)\n", ee);
      if (c.exec) execDestroy(c.exec);
      if (c.tex) texDestroy(c.tex);
      memDestroy(c.mem);
      return 1;
    }
    g_limit_exec = c.exec;
    mem_limit_idle = limit_idle;
    texSetRun(c.tex, on_tex_run, &c);
    texSetGone(c.tex, on_tex_gone, &c);
    execKernels(c.exec, texKernelSource());

    if (!gpu_map_pages(&c, c.io_va, c.io_pages, 64)) {
      fprintf(stderr, "FAIL: map IO pages to GPU: %s\n", c.last_fault);
      rc = 1;
      goto teardown;
    }
    c.io_gpu_npages = 64u;

    ExecPipelineDesc pd = {.compute_lib = lib.bytes, .compute_bytes = lib.length, .group = {64, 1, 1}};
    char pwhy[160] = {0};
    c.pipe = execPipeline(c.exec, &pd, pwhy);
    if (!c.pipe) {
      fprintf(stderr, "FAIL: execPipeline: %s\n", pwhy);
      rc = 1;
      goto teardown;
    }

    rc = places_phase(&c, own) && (own || levels_phase(&c)) ? 0 : 1;

  teardown:
    if (c.exec && !execIsDead(c.exec)) {
      uint32_t unmap_none[64];
      for (uint32_t ui = 0; ui < 64u; ui++) unmap_none[ui] = MEM_NONE;
      if (c.tex_gpu_npages > 0u) {
        (void)gpu_map_pages(&c, c.tex_va, unmap_none, c.tex_gpu_npages);
        c.tex_gpu_npages = 0u;
      }
      if (c.io_gpu_npages > 0u) {
        (void)gpu_map_pages(&c, c.io_va, unmap_none, c.io_gpu_npages);
        c.io_gpu_npages = 0u;
      }
      execDrain(c.exec);
    }
    mem_limit_idle = NULL;
    if (c.tex) { texDestroy(c.tex); c.tex = NULL; }
    if (c.exec) { execDestroy(c.exec); c.exec = NULL; }
    if (c.mem) {
      if (c.tex_gpu_npages == 0u) {
        memRelease(c.mem, c.tex_va, 32ull * MEM_PAGE);
        memFree(c.mem, c.tex_pages[0], 32);
      }
      if (c.io_gpu_npages == 0u) {
        memRelease(c.mem, c.io_va, 64ull * MEM_PAGE);
        memFree(c.mem, c.io_pages[0], 64);
      }
      memDestroy(c.mem);
      c.mem = NULL;
    }
  }

  if (rc == 0 && dev) {
    uint64_t alloc_end = (uint64_t)[dev currentAllocatedSize];
    int64_t delta_mb = ((int64_t)alloc_end - (int64_t)alloc_start) / (1024 * 1024);
    if (delta_mb > 16) {
      fprintf(stderr, "FAIL [leak]: Metal allocatedSize grew +%lld MiB after full teardown\n",
              (long long)delta_mb);
      return 1;
    }
    memLimitReport();
    printf("test_exec_places_gpu%s: PASSED (Metal delta=%+lld MiB)\n", own ? " own" : "", (long long)delta_mb);
  }
  return rc;
}
// Every end of the test passes here: over the memory limit its own result does not count.
int main(int argc, char **argv) { return memLimitRc(test_main(argc, argv)); }
