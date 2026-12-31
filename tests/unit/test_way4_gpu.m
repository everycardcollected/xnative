// Textures whose Metal texture starts at the finest level somebody names (execTextureLazyByLevel, execTextureFirst),
// on the real GPU, through the calls the game uses: the engine's own conversion jobs, copies, views, rows, places.
//
//   test_way4_gpu          every case; 0 = all right
//   test_way4_gpu --neg    plants faults, one at a time; 0 = each was found
// Run it with XNATIVE_TM_DIRECT=1 (jobs written directly), with WAY4_SWITCH=1 as well (changed by chance before each batch), and
// without (copied). Needs XN_GPU_LEASE_HELD=1; at most 768 MiB.
//
// The content is random blocks. After each step every level and slice is looked at in two ways that share nothing with the code under test:
//   bytes   the Metal texture itself is read back. Which level of the game its level 0 is follows from its number of levels alone.
//   rows    a shader reads every texel through each row, in the plain table and in the one converted shaders use, against a texture
//           of the test's own with the expected blocks. Size and number of levels as the shader sees them are compared as well.
// So a job for the wrong level is found even if it fits there, which no check in the engine can see.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <objc/runtime.h>
#include <execinfo.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "mem.h"
#include "mem_limit.h"
#include "xn_ledger.h"
#include "xn_left_bound.h"
#include "tex.h"
#include "tex_internal.h"
#include "exec.h"
#include "exec_dev.h"
#include "xn_prof.h"
#include "xn_tm.h"
#include "xn_tm_direct.h"
#include "xn_tm_tex.h"

enum { LEVELS = 13, SLICES = 4, ROWS = 8, PAGES = 512, SLOTS = 1024, NEVER = 255 };
static const uint64_t COPY_AT = 16ull << 20, OUT_AT = 28ull << 20, MARK_AT = 30ull << 20;
enum { ZERO, GUEST, COPIED, ANY };                     // what a level has to show; ANY: given back and taken again at once, not laid down
enum { FAULT_NONE, FAULT_LEVEL, FAULT_ROW, FAULT_UNNAMED, FAULT_ZERO, FAULT_EARLY, FAULT_PART, FAULT_CLEAR, FAULT_LATER, FAULT_DUE, FAULT_STALE, FAULTS };
static const char *const fault_name[FAULTS] = {"", "a job goes to the level above, where it fits", "the rows are one level off", "a level is used and never named", "a level that was not filled counts as filled", "the old texture goes while work with it is under way", "a level shows with a part that nothing has filled", "a texture is not cleared when it gets a used place", "a conversion put after a draw holds a level back from it", "a part that is due is not waited for",
  "levels that went with the storage hold a finer one back"};

typedef struct { uint64_t out_va, ref, desc; uint32_t row, level, slice, ref_level, w, h, arr, zero, channels, reps, pad[2]; } Look;
typedef struct { uint32_t wrong, first, w, h, levels, pad[3]; } Seen;
_Static_assert(sizeof(Look) == 72 && sizeof(Seen) == 32, "as in way4_check.metal");
typedef struct { uint64_t va, view, more; } Desc;

static id<MTLDevice> dev;
static id<MTLCommandQueue> own;                         // for reading back, when the engine is idle
static Mem *mem;
static Exec *ex;
static ExecHandle looker;
static uint64_t io;
static uint64_t msc_table;
static uint32_t next_row = 1, fails, quiet, looks, fault, steps;
static uint64_t texels, bytes_read;
static _Atomic uint32_t engine_faults;
static char engine_said[256];
#define FAIL(...) do { if (!fails++ || !quiet) { if (!quiet && fails <= 40) { fprintf(stderr, "FAIL "); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } } while (0)
#define CHECK(x, ...) do { if (!(x)) FAIL(__VA_ARGS__); } while (0)
static uint32_t cases_due, cases_ran;                  // a test that ends early must not look right
static int cases_differ(void) { printf("cases: %u of %u ran%s\n", cases_ran, cases_due, cases_ran == cases_due ? "" : ", WRONG"); fflush(stdout); return cases_ran != cases_due; }
static _Noreturn void stop(const char *what) { (void)cases_differ(); fprintf(stderr, "STOP: %s; engine: %s\n", what, engine_said); if (ex) execDrain(ex); _exit(MEM_LIMIT_BROKEN); }
static uint32_t rnd(void) { static uint64_t x = 0x9E3779B97F4A7C15ull; x ^= x << 13; x ^= x >> 7; x ^= x << 17; return (uint32_t)(x >> 16); }
static uint32_t at_level(uint32_t v, uint32_t m) { return v >> m ? v >> m : 1; }
static uint32_t blocks(uint32_t v, uint32_t m) { return (at_level(v, m) + 3) / 4; }

static void on_ended(void *u, uint64_t t, int failed) { (void)u; (void)t; if (failed) atomic_fetch_add(&engine_faults, 1); }
static void on_fault(void *u, const char *name, const char *detail) {
  (void)u;
  if (!atomic_fetch_add(&engine_faults, 1)) snprintf(engine_said, sizeof engine_said, "%s: %s", name ? name : "?", detail ? detail : "");
}
static int limit_idle(uint64_t ns) { return execWaitIdleNoFault(ex, ns) || execIsDead(ex); }
static void guest_write(uint64_t va, const void *from, size_t n) {
  uint64_t bad = 0;
  void *p = memHostBegin(mem, va, n, MEM_W, &bad);
  if (!p) stop("the guest's memory cannot be written");
  memcpy(p, from, n);
  memHostEnd(mem, va, n);
}
static void guest_read(uint64_t va, void *to, size_t n) {
  uint64_t bad = 0;
  void *p = memHostBegin(mem, va, n, MEM_R, &bad);
  if (!p) stop("the guest's memory cannot be read");
  memcpy(to, p, n);
  memHostEnd(mem, va, n);
}
static uint64_t submit(ExecStream *s) {
  memLimitCheck();
  s->version = EXEC_VERSION;
  const uint64_t t = execSubmit(ex, 0, s);
  if (!t) stop("a submit was refused");
  return t;
}
// The executor's thread reads a stream's arrays after the submit has returned: they live until everything has run.
static void *kept[256];
static uint32_t nkept;
static void *keep(size_t n, size_t each) { void *p = calloc(n, each); if (!p || nkept == 256) stop("no memory"); return kept[nkept++] = p; }
static void drain(void) { execDrain(ex); while (nkept) free(kept[--nkept]); }
static void tick(void) {                               // a ticket without use of a texture
  ExecOp op = {EXEC_OP_LABEL, 0};
  ExecLabel lb = {.va = io + OUT_AT + (3ull << 20), .value = 1, .bytes = 4};
  submit(&(ExecStream){.nops = 1, .ops = &op, .nlabels = 1, .labels = &lb});
  drain();
}

// a texture and what it has to show
typedef struct { ExecHandle view; uint32_t row, base, levels, srgb, channels; } RowOf;     // view 0: the texture itself
typedef struct {
  const char *name;
  TexDesc d; TexLayout l; XnTmTex *t;
  uint32_t bc1, block, slices, levels;                 // block: bytes
  ExecHandle h;
  uint32_t first, held;                                // named; what the Metal texture has to start at
  uint8_t state[SLICES][LEVELS];
  uint32_t from, to, lost;                             // what every row may show: the levels something has filled; below `lost` they went meanwhile
  uint8_t *want[SLICES][LEVELS], *copied[SLICES][LEVELS];
  __strong id<MTLTexture> ref, ref_srgb;
  RowOf rows[ROWS]; uint32_t nrows;
} T;
// The rule of xn_tex_levels.h, written down again: never later than named, 128 texels on the longer side, whole blocks.
static uint32_t start_of(const T *x, uint32_t named) {
  uint32_t s = 0;
  for (uint32_t m = 1; m < x->levels && m <= named; m++) {
    const uint32_t w = x->d.width >> m, h = x->d.height >> m;
    if (w && h && MAX(w, h) >= 128 && w % 4 == 0 && h % 4 == 0) s = m;
  }
  return s;
}
static size_t level_bytes(const T *x, uint32_t m) { return (size_t)blocks(x->d.width, m) * blocks(x->d.height, m) * x->block; }
static const uint8_t *expected(const T *x, uint32_t s, uint32_t m, uint8_t *empty) {
  if (x->state[s][m] == GUEST || (fault == FAULT_ZERO && x->state[s][m] == ZERO)) return x->want[s][m];
  if (x->state[s][m] == COPIED) return x->copied[s][m];
  const uint64_t one = x->bc1 ? 0xFFFFFFFF00000000ull : 0;                                  // reads 0 0 0 0
  for (size_t i = 0; i < level_bytes(x, m) / 8; i++) memcpy(empty + i * 8, &one, 8);
  return empty;
}
// After conversions or a copy, `finest` the finest level they bring (NEVER: none): only that makes a texture larger, not a name.
// The levels given back are empty when they come again.
static void fits(T *x, uint32_t finest) {
  uint32_t now = start_of(x, x->first);
  if (now < x->held) now = x->held;                    // named, and nothing has filled it
  if (finest != NEVER) now = MIN(now, start_of(x, finest));
  for (uint32_t s = 0; s < x->slices; s++) for (uint32_t m = 0; m < now; m++) x->state[s][m] = ZERO;
  x->held = now;
  x->lost = MAX(x->lost, now);
}
static uint32_t hidden;                                // a bit for each level that must not show yet, although a part of it is filled
// The rule for rows, written down again: from the finest filled level up to the first that nothing has filled, but never without the
// levels that they show already: then those stay until the gap is filled.
static void shows(T *x) {
  int is[LEVELS + 1] = {0};
  for (uint32_t s = 0; s < x->slices; s++) for (uint32_t m = x->held; m < x->levels; m++) is[m] |= !(hidden >> m & 1) && (x->state[s][m] == GUEST || x->state[s][m] == COPIED);
  const uint32_t was = MAX(x->from, x->lost), end = x->to;
  x->lost = 0;
  for (x->from = 0; x->from < x->levels && !is[x->from]; x->from++) {}
  for (x->to = x->from; x->to < x->levels && is[x->to]; x->to++) {}
  if (was < end && x->to < was) { x->from = was; x->to = end; }
}
static void name(T *x, uint32_t m) { if (fault != FAULT_UNNAMED) execTextureFirst(ex, x->h, m, 0); if (m < x->first) x->first = m; }
static void give_back(T *x, uint32_t m) { execTextureFirst(ex, x->h, m, 1); x->first = m; }

static void add_row(T *x, uint32_t base, uint32_t levels, int srgb, int channels) {
  RowOf *r = &x->rows[x->nrows++];
  if (x->nrows > ROWS) stop("too many rows");
  *r = (RowOf){.row = next_row++, .base = base, .levels = levels, .srgb = srgb != 0, .channels = channels != 0};
  const uint32_t plain = x->bc1 ? MTLPixelFormatBC1_RGBA : MTLPixelFormatBC7_RGBAUnorm, other = x->bc1 ? MTLPixelFormatBC1_RGBA_sRGB : MTLPixelFormatBC7_RGBAUnorm_sRGB;
  if (base || srgb || levels != x->levels) r->view = execTextureView(ex, x->h, srgb ? other : plain, base, levels, 0, x->slices);
  if ((base || srgb || levels != x->levels) && !r->view) stop("no view");
  if (!execViewRow(ex, r->row, 1, r->view ? r->view : x->h, 0, 0, channels ? 4u | 5u << 3 | 4u << 6 | 1u << 9 : 0)) stop("no row");
}
static void *mtl(ExecHandle h) { return execTextureNative(h); }

// The jobs the engine makes for the texture, of the levels in `mask` only. sync 0: they are only handed over.
static uint32_t only_slice = NEVER;                    // jobs of this slice only
static void convert(T *x, uint32_t mask, int sync) {
  const XnTmRange all = {.id = 1, .handle = x->h, .va = io, .hi = x->l.bytes};
  const uint32_t n = xnTmTexJobs(x->t, &all, 0, NULL, 0);
  GpuConvertJob *j = malloc((n + 1) * sizeof *j);
  if (!n || !j) stop("no jobs");
  xnTmTexJobs(x->t, &all, 0, j, n);
  uint32_t k = 0, finest = NEVER;
  for (uint32_t i = 0; i < n; i++) {
    if (!(mask >> j[i].level & 1) || (only_slice != NEVER && j[i].slice != only_slice)) continue;
    finest = MIN(finest, j[i].level);
    j[k++] = j[i];
    if (fault == FAULT_LEVEL && j[k - 1].level > 1 && j[k - 1].level - 1u >= x->held) j[k - 1].level--;
  }
  if (!k) stop("no jobs for these levels");
  memLimitCheck();
  if (getenv("WAY4_SWITCH")) __atomic_store_n(&g_xn_tm_direct_ask, rnd() & 1, __ATOMIC_RELAXED);   // as a control script does while the game runs
  if (sync) execConvertSync(ex, j, k); else execConvert(ex, j, k);
  free(j);
  if (finest < x->first) x->first = finest;
  fits(x, finest);
  for (uint32_t s = 0; s < x->slices; s++) for (uint32_t m = 0; m < x->levels; m++) if (mask >> m & 1 && (only_slice == NEVER || s == only_slice)) x->state[s][m] = GUEST;
}
// The game's copy into one level of one slice.
static void copy_into(T *x, uint32_t s, uint32_t m) {
  const size_t n = level_bytes(x, m);
  if (n > OUT_AT - COPY_AT) stop("the level is too large");
  if (!x->copied[s][m] && !(x->copied[s][m] = malloc(n))) stop("no memory");
  for (size_t i = 0; i < n; i += 4) { const uint32_t v = rnd(); memcpy(x->copied[s][m] + i, &v, 4); }
  guest_write(io + COPY_AT, x->copied[s][m], n);
  ExecOp op = {EXEC_OP_COPY, 0};
  ExecCopy c = {.kind = EXEC_COPY_TO_TEXTURE, .to_texture = x->h, .to_level = (uint16_t)m, .to_slice = (uint16_t)s, .from_va = io + COPY_AT, .bytes = n,
                .row_bytes = (uint64_t)blocks(x->d.width, m) * x->block, .size = {at_level(x->d.width, m), at_level(x->d.height, m), 1}};
  submit(&(ExecStream){.nops = 1, .ops = &op, .ncopies = 1, .copies = &c});
  drain();
  if (m < x->first) x->first = m;
  fits(x, m);
  x->state[s][m] = COPIED;
}

// looking
// Hands n looks over. mark: written to the guest's memory by the GPU once they have ended (0: nothing).
static void looks_of(Look *q, uint32_t n, uint64_t mark) {
  if (n > SLOTS) stop("too many looks");
  ExecOp *ops = keep(n + 1, sizeof *ops);
  ExecDispatch *disp = keep(n, sizeof *disp);
  ExecBind *bind = keep(n, sizeof *bind);
  uint8_t *up = keep(n, 256);
  ExecStream *st = keep(1, sizeof *st);
  ExecLabel *lb = keep(1, sizeof *lb);
  *lb = (ExecLabel){.va = io + MARK_AT, .value = mark, .bytes = 8};
  ops[n] = (ExecOp){EXEC_OP_LABEL, 0};
  Seen *none = calloc(n, sizeof *none);
  if (!none) stop("no memory");
  for (uint32_t i = 0; i < n; i++) {
    none[i].first = ~0u;
    q[i].out_va = io + OUT_AT + i * sizeof(Seen);
    memcpy(up + i * 256, &q[i], sizeof *q);
    ops[i] = (ExecOp){EXEC_OP_DISPATCH, i};
    bind[i].compute = (ExecStageData){.user_at = i * 256, .user_words = sizeof *q / 4};
    disp[i] = (ExecDispatch){.pipeline = looker, .bind = i, .count = {(q[i].w + 7) / 8, (q[i].h + 7) / 8, 1}};
    texels += (uint64_t)q[i].w * q[i].h * q[i].reps;
  }
  guest_write(io + OUT_AT, none, n * sizeof *none);
  *st = (ExecStream){.nops = n + (mark != 0), .ops = ops, .nlabels = mark != 0, .labels = lb, .ndispatches = n, .dispatches = disp, .nbinds = n, .binds = bind, .upload = up, .upload_bytes = n * 256};
  free(none);
  submit(st);
}
static Look look_at(const T *x, const RowOf *r, uint32_t m, uint32_t s, int msc) {          // m: the game's level
  const uint32_t from = MAX(r->base, x->from);
  return (Look){.ref = (r->srgb ? x->ref_srgb : x->ref).gpuResourceID._impl, .desc = msc ? msc_table : 0, .row = r->row, .level = m - from, .slice = s, .ref_level = m,
                .w = at_level(x->d.width, m), .h = at_level(x->d.height, m), .arr = x->slices > 1, .zero = x->state[s][m] == ZERO && fault != FAULT_ZERO, .channels = r->channels, .reps = 1};
}
static void judge(const T *x, const Look *q, uint32_t n, const char *when) {
  Seen *o = malloc(n * sizeof *o);
  if (!o) stop("no memory");
  guest_read(io + OUT_AT, o, n * sizeof *o);
  for (uint32_t i = 0; i < n; i++) {
    const RowOf *r = NULL;
    for (uint32_t k = 0; k < x->nrows; k++) if (x->rows[k].row == q[i].row) r = &x->rows[k];
    const uint32_t from = MAX(r->base, x->from), end = MIN(r->base + r->levels, x->to);
    looks++;
    CHECK(!o[i].wrong, "%s, %s: row of level %u+%u%s%s%s, slice %u, level %u (the game's %u, %s): %u of %u texels wrong, the first at or behind %u,%u", x->name, when, r->base, r->levels,
          r->srgb ? " sRGB" : "", r->channels ? " channels" : "", q[i].desc ? ", converted shaders' table" : "", q[i].slice, q[i].level, q[i].ref_level, q[i].zero ? "empty" : "filled", o[i].wrong,
          q[i].w * q[i].h * q[i].reps, o[i].first & 65535, o[i].first >> 16);
    CHECK(o[i].w == q[i].w && o[i].h == q[i].h && o[i].levels == end - from, "%s, %s: row of level %u+%u, level %u: the shader sees %ux%u and %u levels, not %ux%u and %u", x->name, when,
          r->base, r->levels, q[i].level, o[i].w, o[i].h, o[i].levels, q[i].w, q[i].h, end - from);
  }
  free(o);
}
static void update_ref(T *x) {                         // the GPU is idle
  uint8_t *empty = malloc(level_bytes(x, 0));
  if (!empty) stop("no memory");
  for (uint32_t s = 0; s < x->slices; s++) for (uint32_t m = 0; m < x->levels; m++)
    [x->ref replaceRegion:MTLRegionMake2D(0, 0, at_level(x->d.width, m), at_level(x->d.height, m)) mipmapLevel:m slice:s
                withBytes:expected(x, s, m, empty) bytesPerRow:(NSUInteger)blocks(x->d.width, m) * x->block bytesPerImage:0];
  free(empty);
}
static void rows_right(T *x, const char *when) {
  static Look q[SLOTS];
  uint32_t n = 0;
  shows(x);
  for (uint32_t k = 0; k < x->nrows; k++) {
    const RowOf *r = &x->rows[k];
    for (uint32_t s = 0; s < x->slices; s++) for (uint32_t m = MAX(r->base, x->from); m < MIN(r->base + r->levels, x->to); m++) {
      if (x->state[s][m] == ANY) continue;
      if (n + 2 > SLOTS) stop("too many looks");
      for (int msc = 0; msc < 2; msc++) {
        q[n] = look_at(x, r, m, s, msc);
        if (fault == FAULT_ROW && q[n].level) q[n].level--;
        n++;
      }
    }
  }
  looks_of(q, n, 0);
  drain();
  judge(x, q, n, when);
}
static void bytes_right(T *x, const char *when) { @autoreleasepool {
  id<MTLTexture> t = (__bridge id<MTLTexture>)mtl(x->h);
  if (!t) { FAIL("%s, %s: no Metal texture", x->name, when); return; }
  const uint32_t have = (uint32_t)t.mipmapLevelCount;
  CHECK(x->levels - have == x->held, "%s, %s: starts at level %d, not %u", x->name, when, (int)x->levels - (int)have, x->held);
  if (have > x->levels) return;
  const uint32_t held = x->levels - have;
  CHECK(t.width == at_level(x->d.width, held) && t.height == at_level(x->d.height, held) && t.arrayLength == x->slices, "%s, %s: %lux%lu, %lu slices for level %u", x->name, when,
        (unsigned long)t.width, (unsigned long)t.height, (unsigned long)t.arrayLength, held);
  CHECK(!t.isSparse, "%s, %s: tiled", x->name, when);
  size_t all = 0;
  for (uint32_t m = held; m < x->levels; m++) all += (level_bytes(x, m) + 255) / 256 * 256 * x->slices;
  id<MTLBuffer> back = [dev newBufferWithLength:all options:MTLResourceStorageModeShared];
  uint8_t *empty = malloc(level_bytes(x, 0));
  if (!back || !empty) stop("no memory");
  id<MTLCommandBuffer> cb = [own commandBuffer];
  id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
  size_t at = 0;
  for (uint32_t s = 0; s < x->slices; s++) for (uint32_t m = held; m < x->levels; m++) {
    [e copyFromTexture:t sourceSlice:s sourceLevel:m - held sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(at_level(x->d.width, m), at_level(x->d.height, m), 1)
              toBuffer:back destinationOffset:at destinationBytesPerRow:(NSUInteger)blocks(x->d.width, m) * x->block destinationBytesPerImage:level_bytes(x, m)];
    at += (level_bytes(x, m) + 255) / 256 * 256;
  }
  [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
  if (cb.error) stop("reading back failed");
  at = 0;
  for (uint32_t s = 0; s < x->slices; s++) for (uint32_t m = held; m < x->levels; m++) {
    const size_t n = level_bytes(x, m);
    const uint8_t *is = (uint8_t *)back.contents + at, *want = expected(x, s, m, empty);
    size_t bad = 0, first = 0;
    if (x->state[s][m] != ANY && memcmp(is, want, n)) for (size_t i = 0; i < n; i += x->block) if (memcmp(is + i, want + i, x->block) && !bad++) first = i / x->block;
    CHECK(!bad, "%s, %s: slice %u level %u (%s): %zu of %zu blocks wrong, the first %zu", x->name, when, s, m, (const char *[]){"empty", "converted", "copied", ""}[x->state[s][m]], bad, n / x->block, first);
    at += (n + 255) / 256 * 256;
    bytes_read += n;
  }
  free(empty);
} }
static void right(T *x, const char *when) { update_ref(x); rows_right(x, when); bytes_right(x, when); steps++; }

// when does a Metal texture go
static _Atomic uint32_t gone;                          // 1: it went, and the long work had ended; 2: it went before that
static uint64_t mark;                                  // of the long work
static int long_ended(void) { uint64_t v = 0; guest_read(io + MARK_AT, &v, 8); return v == mark; }
@interface Guard : NSObject @end
@implementation Guard
- (void)dealloc { atomic_store(&gone, long_ended() ? 1 : 2); }
@end
static char guard_key;
static void watch(T *x) { @autoreleasepool {
  atomic_store(&gone, 0);
  objc_setAssociatedObject((__bridge id)mtl(x->h), &guard_key, [Guard new], OBJC_ASSOCIATION_RETAIN);
} }
// Long work reads the levels that stay; meanwhile the texture gets smaller. The work must see the old one to its end.
// NEVER: it stays as large and moves to another place, because the heap it is in is to become empty.
static void change_under_work(T *x, uint32_t to) {
  static Look q[8];
  uint32_t n = 0;
  const int move = to == NEVER;
  const uint32_t m = move ? x->held : start_of(x, to);
  update_ref(x);
  shows(x);                                            // not changed below: the looks are made for these levels
  watch(x);
  for (uint32_t k = 0; k < 8; k++, n++) {
    q[n] = look_at(x, &x->rows[k % 2], m, k % x->slices, k / 2 % 2);
    q[n].reps = (uint32_t)((400ull << 20) / ((uint64_t)q[n].w * q[n].h));
  }
  ExecLevelsStats a, b;
  execLevelsStats(ex, &a);
  const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  mark++;
  looks_of(q, n, mark);
  if (move) execPlacesMoveEvery(ex, 1); else give_back(x, to);
  convert(x, 1u << (x->levels - 1), 0);                // a batch of conversions is when it happens
  int under_way = 0;
  // Planted: only the guard goes early, the texture itself stays: no memory in use is given back.
  if (fault == FAULT_EARLY) @autoreleasepool { objc_setAssociatedObject((__bridge id)mtl(x->h), &guard_key, nil, OBJC_ASSOCIATION_RETAIN); }
  while (!under_way && !long_ended()) { execLevelsStats(ex, &b); under_way = (move ? b.moved > a.moved : b.coarser > a.coarser) && !long_ended(); usleep(100); }
  drain();
  execPlacesMoveEvery(ex, 0);
  const double ms = (double)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0) / 1e6;
  CHECK(under_way, "%s: the texture changed only after the long work (%.0f ms): this proves nothing", x->name, ms);
  judge(x, q, n, "long work during the change");
  // A texture with storage of its own is held by the ledger until it commits, and with few removals that waits for something new
  // (xnLedgerSetRemovePacing). In the game something new comes all the time; here the commit is asked for.
  for (int i = 0; i < 200 && !atomic_load(&gone); i++) { tick(); if (i == 20) (void)xnLedgerCommit(memLedger(mem), XN_LEDGER_COMMIT_SHUTDOWN); usleep(2000); }
  CHECK(atomic_load(&gone), "%s: the old texture never went", x->name);
  CHECK(atomic_load(&gone) != 2, "%s: the old texture went before the work with it had ended", x->name);
}

// A finer level is named while the executor makes the texture smaller, at every moment of that: it must come back by itself.
static void named_while_it_shrinks(T *x) {
  uint32_t low = 0, met = 0;
  for (uint32_t i = 0; i < 600; i++) @autoreleasepool {
    ExecLevelsStats a, b;
    execLevelsStats(ex, &a);
    execTextureFirst(ex, x->h, 3, 1);
    convert(x, 1u << (x->levels - 1), 0);
    const uint64_t until = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + i % 300 * 1000;
    while (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) < until) {}
    execTextureFirst(ex, x->h, 0, 0);
    drain();
    convert(x, 1u << (x->levels - 1) | 1u, 0);         // a name alone brings nothing: its conversions do
    drain();
    execLevelsStats(ex, &b);
    met += b.coarser > a.coarser;
    if (i % 8 == 7) { for (int k = 0; k < 4; k++) { tick(); (void)xnLedgerCommit(memLedger(mem), XN_LEDGER_COMMIT_SHUTDOWN); execPlacesLook(ex); usleep(1000); } }   // the old ones go
    @autoreleasepool { low += ((__bridge id<MTLTexture>)mtl(x->h)).width != x->d.width; }
  }
  if (!quiet) printf("%s: named while it shrinks, 600 times: %u times it had got smaller, %u times it stayed so\n", x->name, met, low);
  CHECK(met && !low, "%s: %u times the named level stayed away (%u met)", x->name, low, met);
}

// one texture through all of it
static void places_empty(const char *name_, uint64_t places) {
  ExecPlacesStats s = {0};
  for (int i = 0; i < 400; i++) {
    tick();
    execPlacesLook(ex);
    (void)execPlacesStats(ex, &s);
    if (s.places == places && !s.big && !s.big_bytes && !s.big_waiting_bytes) return;
    usleep(5000);
  }
  FAIL("%s: at the end %llu places (wanted %llu), %llu large heaps with %llu bytes, %llu waiting", name_, s.places, places, s.big, s.big_bytes, s.big_waiting_bytes);
}
// Textures that are released as soon as they have storage, never used, while long work runs: their clearing comes after the release was
// put. Storage and places have to be free again after that.
static void released_at_once(T *x) {
  enum { N = 24 };
  static Look q[8];
  ExecPlacesStats s0 = {0};
  ExecLevelsStats a, b;
  for (int i = 0; i < 40; i++) { tick(); execPlacesLook(ex); usleep(500); }   // what went before this is gone
  (void)execPlacesStats(ex, &s0);
  execLevelsStats(ex, &a);
  for (int turn = 0; turn < 3; turn++) {               // storage and cleared; with a row; not even storage
    update_ref(x);
    for (uint32_t k = 0; k < 8; k++) {
      q[k] = look_at(x, &x->rows[k % 2], x->held, k % x->slices, k / 2 % 2);
      q[k].reps = (uint32_t)((400ull << 20) / ((uint64_t)q[k].w * q[k].h));
    }
    looks_of(q, 8, ++mark);
    const ExecTextureDesc td = {.format = MTLPixelFormatRGBA8Unorm, .type = MTLTextureType2D, .usage = MTLTextureUsageShaderRead, .width = 256, .height = 256, .depth = 1, .levels = 1, .slices = 1, .samples = 1};
    for (int i = 0; i < N; i++) {
      const ExecHandle h = execTextureLazy(ex, &td);
      if (!h) stop("no texture");
      execTexturePlace(h);
      const uint32_t row = turn == 1 ? next_row++ : 0;
      if (row && !execViewRow(ex, row, 1, h, 0, 0, 0)) stop("no row");
      if (turn < 2 && !execTextureMaterialize(ex, h)) stop("no storage");
      if (row) execRowReleaseAfterQueued(ex, row);
      execReleaseAfterQueued(ex, h);
    }
    if (long_ended()) FAIL("%s: NOT RUN: the long work ended before the release", x->name);
    tick();
    drain();
    places_empty("released at once", s0.places);
  }
  execLevelsStats(ex, &b);
  CHECK(b.kept_young == a.kept_young, "released at once: %llu textures stay for good", b.kept_young - a.kept_young);
  if (!quiet) printf("released at once: %llu cleared after that, %llu kept\n", b.cleared - a.cleared, b.kept_young - a.kept_young);
}
// Three heaps of textures nobody looks at; most go again, so that all could be in one, and x lies in the emptiest.
static void moves(T *x) { @autoreleasepool {
  enum { MOST = 90 };
  static ExecHandle f[MOST];
  uint32_t n = 0, others = 0, left[2] = {0};
  __strong id<MTLHeap> other[2] = {nil}, mine = ((__bridge id<MTLTexture>)mtl(x->h)).heap;
  const ExecTextureDesc td = {.format = MTLPixelFormatRGBA8Unorm, .type = MTLTextureType2D, .usage = MTLTextureUsageShaderRead, .width = 512, .height = 512, .depth = 1, .levels = 1, .slices = 1, .samples = 1};
  for (; n < MOST; n++) {
    if (!(f[n] = execTextureLazy(ex, &td))) stop("no texture");
    execTexturePlace(f[n]);
    if (!execTextureMaterialize(ex, f[n])) stop("no storage");
    id<MTLHeap> h = ((__bridge id<MTLTexture>)mtl(f[n])).heap;
    if (h != mine && h != other[0] && others < 2) other[others++] = h;
  }
  for (uint32_t i = 0; i < n; i++) {
    id<MTLHeap> h = ((__bridge id<MTLTexture>)mtl(f[i])).heap;
    const int o = h == other[0] ? 0 : h == other[1] ? 1 : -1;
    if (o >= 0 && left[o]++ < 8) continue;
    execReleaseAfterQueued(ex, f[i]); f[i] = 0;
  }
  CHECK(others == 2, "%s: only %u other heaps", x->name, others);
  for (int i = 0; i < 40; i++) { tick(); if (i == 5) (void)xnLedgerCommit(memLedger(mem), XN_LEDGER_COMMIT_SHUTDOWN); execPlacesLook(ex); usleep(500); }
  ExecPlacesStats a = {0}, b = {0};
  (void)execPlacesStats(ex, &a);
  change_under_work(x, NEVER);
  CHECK(((__bridge id<MTLTexture>)mtl(x->h)).heap != mine, "%s: it did not move", x->name);
  right(x, "moved");
  for (int i = 0; i < 400 && b.emptied <= a.emptied; i++) { tick(); if (i % 50 == 5) (void)xnLedgerCommit(memLedger(mem), XN_LEDGER_COMMIT_SHUTDOWN); execPlacesLook(ex); (void)execPlacesStats(ex, &b); usleep(1000); }
  CHECK(b.emptied > a.emptied, "%s: no heap went back", x->name);
  right(x, "moved, and the old heap is gone");
  for (uint32_t i = 0; i < n; i++) if (f[i]) execReleaseAfterQueued(ex, f[i]);
  drain();
} }
// Up to 128 texels wide: a small texture that always has all its levels. They lie in the same heaps, so they have to move as well.
// A level the game writes all the time: one conversion is always queued. It shows after 8 3D frames, but never with a part that nothing
// has filled, however long that takes. The game's queue is played by one more in the engine's count.
struct LevelCover { uint32_t left, since; uint64_t bits[]; };   // as in exec_metal.m
static void frames(uint32_t n) { while (n--) { xnProfNoteFrame(0, 1000); tick(); } }
// A level is converted, a draw is put, the level is converted again, and exec gets to the draw only then: the draw has to get the level.
// The later conversion is played by one more in the engine's count, that stands behind everything.
static void put_after(T *x) {
  ExecObject *o = (ExecObject *)execObject(x->h);
  ExecLevelsStats a, b;
  give_back(x, 3);
  convert(x, 1u << (x->levels - 1), 1);                // smaller here
  convert(x, 1u << 2, 1);
  execLevelsStats(ex, &a);
  atomic_fetch_add(&o->queued_level[1], 1);
  atomic_fetch_add(&o->queued_uploads, 1);
  convert(x, 1u << 1, 1);
  if (fault != FAULT_LATER) atomic_store(&o->queued_last, UINT64_MAX);
  right(x, "level 1 converted, and once more behind the draw");
  execLevelsStats(ex, &b);
  CHECK(b.shown_ahead == a.shown_ahead + 1 && b.shown_queued == a.shown_queued && b.held_long == a.held_long, "%s: a conversion put after the draw: %llu shown", x->name, b.shown_ahead - a.shown_ahead);
  atomic_store(&o->queued_last, 0);
  atomic_fetch_sub(&o->queued_uploads, 1);
  atomic_fetch_sub(&o->queued_level[1], 1);
  convert(x, 1u << 2, 1);
  right(x, "level 2 after that");
}
// Two finer levels are filled one after the other, and the one between them and the shown ones is missing all the time. The second does
// not make the texture anew, so its rows change only if the rule says so. Without the rule: tests/places/move_mutants.py.
static void gap_of_one(T *x) {
  give_back(x, 3);
  convert(x, 1u << (x->levels - 1), 1);
  convert(x, 1u, 1);
  right(x, "level 0 filled, 1 and 2 missing");
  convert(x, 1u << 1, 1);
  right(x, "level 1 filled as well, 2 missing");
  convert(x, 1u << 2, 1);
  right(x, "the gap is filled");
}
// The storage goes, and with it every level; new storage gets a finer level alone. The old levels must not hold that one back.
static void loses_all(T *x) {
  give_back(x, 3);
  convert(x, 1u << (x->levels - 1), 1);
  drain();
  if (!execTextureDematerializeEx(ex, x->h, EXEC_DEMAT_ALLOW_WRITTEN | EXEC_DEMAT_REQUIRE_IDLE | EXEC_DEMAT_IDLE_ROWS)) { FAIL("%s: the storage did not go", x->name); return; }
  drain(); tick();
  for (uint32_t s = 0; s < x->slices; s++) for (uint32_t m = 0; m < x->levels; m++) x->state[s][m] = ZERO;
  x->lost = x->levels;
  if (!execTextureMaterialize(ex, x->h)) { FAIL("%s: no new storage", x->name); return; }
  if (fault == FAULT_STALE) { ExecObject *o = (ExecObject *)execObject(x->h); o->sh_from = 3; o->sh_to = (uint8_t)x->levels; o->filled = (uint16_t)((1u << x->levels) - 8u); }
  convert(x, 1u << 1, 1);
  right(x, "new storage, only level 1 filled");
  convert(x, ((1u << x->levels) - 1) & ~3u, 1);
  right(x, "the levels behind it after that");
}
static void always_queued(T *x) {
  ExecObject *o = (ExecObject *)execObject(x->h);
  ExecLevelsStats a, b, c;
  give_back(x, 3);
  convert(x, 1u << (x->levels - 1), 1);                // smaller here
  convert(x, 1u << 2, 1);
  execLevelsStats(ex, &a);
  atomic_fetch_add(&o->queued_level[1], 1);
  hidden = 1u << 1;
  only_slice = 0;
  for (int i = 0; i < 3; i++) convert(x, 1u << 1, 1);  // the same part again and again
  frames(20);
  if (fault == FAULT_PART) {
    if (o->covers && o->covers[1]) o->covers[1]->left = 0;
    frames(20);
  }
  right(x, "level 1 always queued, one slice never filled");
  execLevelsStats(ex, &b);
  CHECK(b.held_long == a.held_long && b.shown_queued == a.shown_queued && b.shown_never == a.shown_never, "%s: a level with a part never filled was shown", x->name);
  for (only_slice = 1; only_slice < x->slices; only_slice++) convert(x, 1u << 1, 1);
  only_slice = NEVER;
  frames(20);
  hidden = 0;
  right(x, "level 1 always queued, all of it filled");
  execLevelsStats(ex, &c);
  CHECK(c.held_long == a.held_long + 1 && c.shown_queued == a.shown_queued && c.shown_never == a.shown_never, "%s: a filled level that is always queued: %llu shown", x->name, c.held_long - a.held_long);
  atomic_fetch_sub(&o->queued_level[1], 1);
  convert(x, 1u << 2, 1);
  right(x, "level 2 once more");
}
// The texture's owner says which levels will get more parts soon. The game's owner is played here.
enum { OWNER_ID = 7 };
static _Atomic uint32_t due_now;
static uint32_t say_due(void *ctx, uint32_t id) { (void)ctx; return id == OWNER_ID && fault != FAULT_DUE ? atomic_load(&due_now) : 0; }
static void some_of_level(T *x, uint32_t m, uint32_t from, uint32_t to) { for (only_slice = from; only_slice < to; only_slice++) convert(x, 1u << m, 1); only_slice = NEVER; }
static void some_of_level_1(T *x, uint32_t from, uint32_t to) { some_of_level(x, 1, from, to); }
static void hold_gaps(T *x, int sleeps) {   // with ROWS_SLEEP and without
  extern uint32_t g_xn_gap_hold, g_xn_rows_sleep;
  ExecLevelsStats c, d, e;
  g_xn_rows_sleep = (uint32_t)sleeps;
  // GAP_HOLD: a part without a page is waited for as well, but not for longer than that.
  g_xn_gap_hold = 8;
  give_back(x, 3);
  convert(x, 1u << (x->levels - 1), 1);
  convert(x, 1u << 2, 1);
  execLevelsStats(ex, &d);
  hidden = 1u << 1;
  some_of_level_1(x, 0, 1);
  right(x, "gap hold: a part without a page");
  frames(3);
  right(x, "gap hold: 3 frames on");
  frames(1);
  execLevelsStats(ex, &c);
  CHECK(sleeps ? !c.changes_awake && c.changes_asleep == 1 && c.rows_slept > d.rows_slept : c.changes_awake == 1 && !c.changes_asleep && c.rows_slept == d.rows_slept,
        "%s: gap hold, ROWS_SLEEP %d: %llu row changes count as pending, %llu sleep", x->name, sleeps, c.changes_awake, c.changes_asleep);
  if (!sleeps) {   // one is pending: it holds up a picture only if that shows this very texture, or a view of it
    ExecHandle view = 0;
    for (uint32_t i = 0; i < x->nrows && !view; i++) view = x->rows[i].view;
    CHECK(!execRowsOnlyPending(ex, 0, 0), "%s: ROWS_SLEEP 0 lets a picture through", x->name);
    g_xn_rows_sleep = 2;
    CHECK(execRowsOnlyPending(ex, 0, 0) && !execRowsOnlyPending(ex, x->h, 0) && !execRowsOnlyPending(ex, 0, x->h) && (!view || !execRowsOnlyPending(ex, view, 0)),
          "%s: a pending row change: other picture %d, this texture %d and %d, its view %d", x->name, execRowsOnlyPending(ex, 0, 0), execRowsOnlyPending(ex, x->h, 0), execRowsOnlyPending(ex, 0, x->h), view ? execRowsOnlyPending(ex, view, 0) : 0);
    g_xn_rows_sleep = 0;
  }
  hidden = 0;
  some_of_level_1(x, 1, x->slices);
  frames(2);
  right(x, "gap hold: the part has come");
  execLevelsStats(ex, &e);
  CHECK(e.shown_part == d.shown_part && e.late_page_later == d.late_page_later, "%s: gap hold: %llu levels with gaps shown", x->name, e.shown_part - d.shown_part);
  give_back(x, 3);
  convert(x, 1u << (x->levels - 1), 1);
  convert(x, 1u << 2, 1);
  some_of_level_1(x, 0, 1);
  frames(20);
  right(x, "gap hold: the part never comes, 20 frames on");
  execLevelsStats(ex, &d);
  CHECK(d.shown_no_page == e.shown_no_page + 1 && !d.shown_due, "%s: gap hold: a level whose part never comes: shown %llu", x->name, d.shown_no_page - e.shown_no_page);
  // Two levels, 6 frames apart: each waits its own 8 frames, the second one is not shown early because the first one's are over.
  give_back(x, 3);
  convert(x, 1u << (x->levels - 1), 1);
  hidden = 1u << 2;
  some_of_level(x, 2, 0, 1);
  frames(6);
  hidden = 1u << 2 | 1u << 1;
  some_of_level_1(x, 0, 1);
  right(x, "gap hold: a second level 6 frames later");
  frames(4);
  hidden = 1u << 1;
  right(x, "gap hold: the first level's time is over, the second one's is not");
  frames(20);
  hidden = 0;
  right(x, "gap hold: both are over");
  g_xn_gap_hold = 0;
  execLevelsStats(ex, &c);
  CHECK(!c.changes_awake && !c.changes_asleep, "%s: gap hold is over: %llu row changes pending, %llu asleep", x->name, c.changes_awake, c.changes_asleep);
  some_of_level_1(x, 1, x->slices);
  convert(x, 1u << 2, 1);
  right(x, "gap hold: all there again");
  g_xn_rows_sleep = 2;
}
static void parts_due(T *x) {
  ExecLevelsStats a, b, c, d, e;
  execTextureId(x->h, OWNER_ID);
  give_back(x, 3);
  convert(x, 1u << (x->levels - 1), 1);
  convert(x, 1u << 2, 1);
  execLevelsStats(ex, &a);
  // A part has a page and is not filled: the level stays hidden, however long, and shows when the part has come.
  atomic_store(&due_now, 1u << 1); hidden = 1u << 1;
  some_of_level_1(x, 0, 1);
  right(x, "a part with a page is not filled yet");
  frames(20);
  right(x, "a part with a page is not filled yet, 20 frames on");
  execLevelsStats(ex, &b);
  CHECK(b.due_held == a.due_held + 1 && b.shown_part == a.shown_part && b.shown_due == a.shown_due, "%s: a level that waits for a part: held %llu, shown %llu", x->name, b.due_held - a.due_held, b.shown_part - a.shown_part);
  some_of_level_1(x, 1, x->slices);
  atomic_store(&due_now, 0); hidden = 0;
  frames(2);
  right(x, "the part has come");
  // A part never gets a page: the level shows, with zeros there. Its page comes later after all: the part is filled, the level stays.
  give_back(x, 3);
  convert(x, 1u << (x->levels - 1), 1);
  convert(x, 1u << 2, 1);
  some_of_level_1(x, 0, 1);
  right(x, "a part without a page");
  frames(20);
  right(x, "a part without a page, 20 frames on");
  execLevelsStats(ex, &c);
  CHECK(c.shown_no_page == b.shown_no_page + 1 && c.shown_due == b.shown_due && c.due_held == b.due_held, "%s: a level without a page for a part: shown %llu", x->name, c.shown_no_page - b.shown_no_page);
  some_of_level_1(x, 1, x->slices);
  right(x, "its page came later");
  execLevelsStats(ex, &d);
  CHECK(d.late_page_later == c.late_page_later + 1 && d.late_page_there == c.late_page_there, "%s: a page that came later counts %llu and %llu", x->name, d.late_page_later - c.late_page_later, d.late_page_there - c.late_page_there);
  // The page goes before the part was filled: nothing is due any more, and the level shows without a conversion.
  give_back(x, 3);
  convert(x, 1u << (x->levels - 1), 1);
  convert(x, 1u << 2, 1);
  atomic_store(&due_now, 1u << 1); hidden = 1u << 1;
  some_of_level_1(x, 0, 1);
  right(x, "a part is due once more");
  atomic_store(&due_now, 0); hidden = 0;
  frames(2);
  right(x, "its page went");
  // Conversions that come with a page edit count as queued before they are.
  give_back(x, 3);
  convert(x, 1u << (x->levels - 1), 1);
  convert(x, 1u << 2, 1);
  const ExecConvert soon = {.texture = x->h, .level = 1};
  execConvertExpect(&soon, 1);
  hidden = 1u << 1;
  some_of_level_1(x, 0, 1);
  right(x, "a conversion comes with a page edit");
  atomic_fetch_sub(&((ExecObject *)execObject(x->h))->queued_level[1], 1);   // as when it has been encoded
  hidden = 0;
  some_of_level_1(x, 1, x->slices);
  frames(2);
  right(x, "it has come");
  execLevelsStats(ex, &e);
  CHECK(!e.shown_due && !e.late_page_there && !e.shown_queued, "%s: %llu levels shown with a part due", x->name, e.shown_due);
  convert(x, 1u << 2, 1);
  right(x, "level 2 after that");
  hold_gaps(x, 0);
  hold_gaps(x, 1);
  hold_gaps(x, 2);
  // What a texture lacks after a conversion was left out, for [TM_BOUND].
  const ExecConvert gone = {.texture = x->h, .level = 1, .va = io, .bytes = x->l.bytes};
  const ExecObject *o = execObject(x->h);
  drain();
  execLeftBoundAdd(ex, &gone, io, x->l.bytes);
  CHECK(o->left && o->left->levels == 1u << 1, "%s: level 1 was left out and does not count as lacking", x->name);
  convert(x, 1u << 2, 1);
  drain();
  CHECK(o->left && o->left->levels == 1u << 1, "%s: a conversion into level 2 fills level 1", x->name);
  convert(x, 1u << 1, 1);
  drain();
  CHECK(o->left && !o->left->levels, "%s: level 1 was converted and still counts as lacking", x->name);
  execLeftBoundAdd(ex, &gone, io, x->l.bytes);
  copy_into(x, 0, 1);
  CHECK(o->left && !o->left->levels, "%s: the game copied into level 1 and it still counts as lacking", x->name);
  frames(2);
  right(x, "after a conversion was left out");
}
static void one(const char *name_, uint32_t format, uint32_t w, uint32_t h, uint32_t levels, uint32_t slices, uint32_t mode) { @autoreleasepool {
  T x = {.name = name_, .bc1 = format == 71, .block = format == 71 ? 8 : 16, .slices = slices, .levels = levels, .first = NEVER, .held = NEVER};
  char why[96] = "";
  TexFormat f;
  ExecPlacesStats s0 = {0}, s1 = {0};
  (void)execPlacesStats(ex, &s0);
  x.d = (TexDesc){.format = format, .dimension = 2, .width = w, .height = h, .depth = 1, .levels = levels, .slices = slices, .samples = 1, .mode = mode};
  if (levels > LEVELS || slices > SLICES || texFormat(format, &f, why) != TEX_OK || texLayout(&x.d, &x.l, why) != TEX_OK || x.l.bytes > COPY_AT || !(x.t = xnTmTexMake(&x.d, why))) stop(why);
  uint8_t *guest = malloc(x.l.bytes);
  if (!guest) stop("no memory");
  for (uint64_t i = 0; i + 4 <= x.l.bytes; i += 4) { const uint32_t v = rnd(); memcpy(guest + i, &v, 4); }
  guest_write(io, guest, x.l.bytes);
  for (uint32_t s = 0; s < slices; s++) for (uint32_t m = 0; m < levels; m++) {
    if (!(x.want[s][m] = malloc(level_bytes(&x, m)))) stop("no memory");
    if (texUntile(&x.d, &x.l, 0, s * levels + m, guest, x.want[s][m], (size_t)blocks(w, m) * x.block) != TEX_OK) stop("texUntile");
  }
  free(guest);
  MTLTextureDescriptor *rd = [MTLTextureDescriptor new];
  rd.textureType = MTLTextureType2DArray; rd.pixelFormat = (MTLPixelFormat)f.metal; rd.width = w; rd.height = h; rd.mipmapLevelCount = levels; rd.arrayLength = slices;
  rd.storageMode = MTLStorageModeShared; rd.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
  x.ref = [dev newTextureWithDescriptor:rd];
  x.ref_srgb = [x.ref newTextureViewWithPixelFormat:x.bc1 ? MTLPixelFormatBC1_RGBA_sRGB : MTLPixelFormatBC7_RGBAUnorm_sRGB];
  if (!x.ref || !x.ref_srgb) stop("no texture to compare with");
  xnLedgerAddMtl(memLedger(mem), x.ref, XN_LEDGER_EXEC_MISC, XN_LEDGER_AUTO_BYTES, 1);
  (void)xnLedgerCommit(memLedger(mem), XN_LEDGER_COMMIT_BEFORE_PUBLISH);

  const ExecTextureDesc td = {.format = f.metal, .type = slices > 1 ? MTLTextureType2DArray : MTLTextureType2D, .usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView,
                              .width = w, .height = h, .depth = 1, .levels = levels, .slices = slices, .samples = 1};
  const int plain = w <= 128;
  if (plain) { x.h = execTextureLazy(ex, &td); execTexturePlace(x.h); }
  else x.h = execTextureLazyByLevel(ex, &td);
  if (!x.h) stop("no texture");
  // Rows from before the texture has any storage.
  add_row(&x, 0, levels, 0, 0);
  add_row(&x, 0, levels, 1, 0);
  add_row(&x, 0, levels, 0, 1);
  add_row(&x, 1, levels - 1, 0, 0);
  add_row(&x, 2, levels - 2, 1, 0);
  const uint32_t all = (1u << levels) - 1;

  if (plain) {
    x.first = 0;
    convert(&x, all, 1);
    right(&x, "small, converted");
    moves(&x);
    convert(&x, 5u, 1);
    right(&x, "small, moved and converted again");
    goto end;
  }
  name(&x, 3);
  convert(&x, all & ~7u, 1);
  right(&x, "starts late");
  name(&x, 2);                                         // no conversion follows: the next thing is a shader that reads it
  fits(&x, NEVER);
  right(&x, "level 2 named, never converted");
  convert(&x, 1u << 1, 1);                             // nobody has named it
  right(&x, "a job for a finer level");
  convert(&x, 1u << 2, 1);
  copy_into(&x, slices - 1, 0);
  right(&x, "a copy into level 0");
  convert(&x, 1u, 1);
  right(&x, "all there");
  (void)execPlacesStats(ex, &s1);

  if (level_bytes(&x, 0) * slices <= 7u << 20) moves(&x);
  change_under_work(&x, 2);
  right(&x, "smaller");
  add_row(&x, 1, levels - 1, 0, 0);                    // a view of a level that is not there at that time
  right(&x, "a view made while the texture starts later");
  name(&x, 0);
  fits(&x, NEVER);
  right(&x, "named again, nothing converted");
  convert(&x, 3u, 1);
  right(&x, "filled again");
  give_back(&x, 2); name(&x, 1);                       // changed its mind before anything happened
  convert(&x, 1u << (levels - 1), 1);
  right(&x, "given back and named at once");
  ExecLevelsStats g0, g1, g2;
  execLevelsStats(ex, &g0);
  give_back(&x, 3);
  convert(&x, 1u << 1, 1);
  for (uint32_t s = 0; s < slices; s++) x.state[s][2] = ANY;
  x.lost = start_of(&x, 3);                            // level 1 is filled, level 2 is not: all rows keep the levels from 3 on
  ExecLevelsStats u0, u1, u2;
  execLevelsStats(ex, &u0);
  right(&x, "smaller and larger in one batch");
  execLevelsStats(ex, &u1);
  frames(3);
  execLevelsStats(ex, &g1);
  convert(&x, 1u << 2, 1);
  right(&x, "the level between them converted");
  execLevelsStats(ex, &u2);
  execLevelsStats(ex, &g2);
  CHECK(g1.gaps == g0.gaps + 1 && g1.gap_open == 1 && g2.gaps == g1.gaps && !g2.gap_open && !g2.gap_open_since && g2.gap_frames == g0.gap_frames + 3, "%s: a level held back for a gap counts %llu times, %llu frames", name_,
        g1.gaps - g0.gaps, g2.gap_frames - g0.gap_frames);
  gap_of_one(&x);
  loses_all(&x);
  if (slices > 1 && !fault) {                          // one slice first: the level shows, and the rest comes late, once
    give_back(&x, 3);
    convert(&x, 1u << (levels - 1), 1);                // smaller here, larger with the next
    convert(&x, 1u << 2, 1);
    ExecLevelsStats v0, v1;
    execLevelsStats(ex, &v0);
    only_slice = 0; convert(&x, 1u << 1, 1);
    right(&x, "one slice of level 1");
    for (only_slice = 1; only_slice < slices; only_slice++) convert(&x, 1u << 1, 1);
    only_slice = NEVER;
    right(&x, "the other slices of it");
    execLevelsStats(ex, &v1);
    CHECK(v1.late_filled[1] == v0.late_filled[1] + 1, "%s: a part that came late counts %llu times", name_, v1.late_filled[1] - v0.late_filled[1]);
    CHECK(v1.shown_part == v0.shown_part + 1, "%s: a level shown with one slice counts %llu times", name_, v1.shown_part - v0.shown_part);
    convert(&x, 1u << 2, 1);
    right(&x, "level 2 again");
  }
  put_after(&x);
  if (slices > 1) always_queued(&x);
  if (slices > 1) parts_due(&x);
  CHECK(!u2.shown_never && !u2.shown_queued, "%s: rows got %llu levels never filled, %llu still queued", name_, u2.shown_never, u2.shown_queued);
  if (start_of(&x, 3) == 3) CHECK(u1.late_filled[1] == u0.late_filled[1], "%s: a level counts that nobody has filled", name_);
  CHECK(u2.late_filled[1] == u1.late_filled[1], "%s: level 2 was hidden until it was filled, and counts as late", name_);

  if (!fault && w == 1024 && slices == 1) released_at_once(&x);
  if (!fault && w == 1024 && slices == 1) named_while_it_shrinks(&x);   // the last step: its levels are not looked at again
end:
  for (uint32_t i = 0; i < x.nrows; i++) execRowReleaseAfterQueued(ex, x.rows[i].row);
  for (uint32_t i = 0; i < x.nrows; i++) if (x.rows[i].view) execReleaseAfterQueued(ex, x.rows[i].view);
  execReleaseAfterQueued(ex, x.h);
  drain();
  places_empty(name_, s0.places);
  if (level_bytes(&x, 0) * slices > 8u << 20 && xnTmDirectState() == XN_TMD_STATE_ON) CHECK(s1.big == 1 && s1.big_made > s0.big_made, "%s: no heap of its own (%llu)", name_, s1.big);
  xnLedgerRemoveMtl(memLedger(mem), x.ref);
  (void)xnLedgerCommit(memLedger(mem), XN_LEDGER_COMMIT_SHUTDOWN);
  for (uint32_t s = 0; s < slices; s++) for (uint32_t m = 0; m < levels; m++) free(x.want[s][m]), free(x.copied[s][m]);
  xnTmTexFree(x.t);
  CHECK(xnLedgerVerify(memLedger(mem)), "%s: the ledger is wrong", name_);
  CHECK(!atomic_load(&engine_faults), "%s: the engine reports %s", name_, engine_said);
} }

// Textures not made by level get a place where another texture's bytes still lie. What nothing filled must be zero, and what was
// converted must stay. 0x5A everywhere is what the game's memory has, and what the textures before had.
// The driver keeps a released heap for about a second, and the cases below release some every few ms: waits until they are back.
static uint32_t gave_back;
static void memory_back(const char *name_) {
  const uint64_t most = 512ull << 20, was = atomic_load(&mem_limit_foot);
  if (was <= most) return;
  for (int i = 0; i < 800 && atomic_load(&mem_limit_foot) > most; i++) usleep(10000);
  gave_back++;
  CHECK(atomic_load(&mem_limit_foot) <= most, "%s: %llu MiB after 8 s of rest, %llu before: released memory does not come back", name_, atomic_load(&mem_limit_foot) >> 20, was >> 20);
}
enum { ONE, NONE, PART };                              // the second textures: only level 1 is converted; nothing is; half of the bytes of level 0 are
typedef struct { const char *name; uint32_t format, type, w, h, depth, slices, levels, how, rows; } Again;   // slices: a cube has 6. rows: 1 if the looking shader can read it, a 2D texture or 2D array with four channels
static uint64_t cleared_least;
static void reused(const Again *c, int by_row) { @autoreleasepool {
  enum { N = 24 };
  const char *const name_ = c->name;
  const uint32_t w = c->w, h = c->h, depth = c->depth, slices = c->slices, levels = c->levels, how = c->how, fails0 = fails;
  char why[96] = "";
  TexFormat f;
  TexLayout l;
  ExecPlacesStats s0 = {0};
  (void)execPlacesStats(ex, &s0);
  const TexDesc td = {.format = c->format, .dimension = c->type == MTLTextureType3D ? 3 : 2, .width = w, .height = h, .depth = depth, .levels = levels, .slices = slices, .samples = 1, .mode = 27};
  XnTmTex *t = NULL;
  if (texFormat(c->format, &f, why) != TEX_OK || texLayout(&td, &l, why) != TEX_OK || l.bytes > COPY_AT || !(t = xnTmTexMake(&td, why))) stop(why);
  uint8_t *guest = malloc(l.bytes);
  if (!guest) stop("no memory");
  memset(guest, 0x5A, l.bytes);
  guest_write(io, guest, l.bytes);
  free(guest);
  const ExecTextureDesc d = {.format = f.metal, .type = c->type, .usage = MTLTextureUsageShaderRead, .width = w, .height = h, .depth = depth, .levels = levels, .slices = slices, .samples = 1};
  const XnTmRange all = {.id = 1, .handle = 1, .va = io, .hi = l.bytes};
  const uint32_t n = xnTmTexJobs(t, &all, 0, NULL, 0);
  GpuConvertJob *j = malloc((n + 1) * sizeof *j);
  if (!n || !j) stop("no jobs");
  // PART: the bytes of level 0 of the first slice, the first half of them.
  XnTmRange part = all;
  if (how == PART) {
    xnTmTexJobs(t, &all, 0, j, n);
    part.lo = l.bytes, part.hi = 0;
    for (uint32_t q = 0; q < n; q++) if (!j[q].level && !j[q].slice) part.lo = MIN(part.lo, j[q].va - io), part.hi = MAX(part.hi, j[q].va - io + j[q].bytes);
    if (part.lo >= part.hi) stop("no jobs of level 0");
    part.hi = part.lo + (part.hi - part.lo) / 2;
  }
  ExecHandle o[2][N];
  struct { void *heap; uint64_t at; } was[N];
  uint32_t met = 0, bad[3] = {0}, through = 0;
  size_t part_bytes = 0;
  for (int turn = 0; turn < 2; turn++) {
    const uint32_t row0 = next_row;
    for (uint32_t i = 0; i < N; i++) {
      const ExecHandle x = o[turn][i] = execTextureLazy(ex, &d);
      if (!x) stop("no texture");
      execTexturePlace(x);
      if (by_row && !execViewRow(ex, next_row++, 1, x, 0, 0, 0)) stop("no row");
      if (!execTextureMaterialize(ex, x)) stop("no storage");
      if (turn && fault == FAULT_CLEAR) ((ExecObject *)execObject(x))->zero_due = 0;
      id<MTLTexture> m = (__bridge id<MTLTexture>)mtl(x);
      if (!turn) was[i].heap = (__bridge void *)m.heap, was[i].at = m.heapOffset;
      else for (uint32_t k = 0; k < N; k++) if (was[k].heap == (__bridge void *)m.heap && was[k].at == m.heapOffset) { met++; break; }
      if (turn && by_row && how == NONE && c->rows) {   // the first work after the storage was made is the look itself
        Look *q = calloc(levels * slices, sizeof *q);
        Seen *a = calloc(levels * slices, sizeof *a);
        if (!q || !a) stop("no memory");
        uint32_t k = 0;
        for (uint32_t lv = 0; lv < levels; lv++) for (uint32_t s = 0; s < slices; s++)
          q[k++] = (Look){.ref = m.gpuResourceID._impl, .row = next_row - 1, .level = lv, .slice = s, .ref_level = lv, .w = at_level(w, lv), .h = at_level(h, lv), .arr = c->type == MTLTextureType2DArray, .zero = 1, .reps = 1};
        looks_of(q, k, 0);
        drain();
        guest_read(io + OUT_AT, a, k * sizeof *a);
        for (uint32_t e = 0; e < k; e++) through++, bad[2] += a[e].wrong || a[e].w != q[e].w || a[e].h != q[e].h || a[e].levels != levels;
        free(q); free(a);
      } else if (turn && (by_row || how == NONE)) tick();   // the rows go over before anything is converted
      if (turn && how == NONE) continue;
      XnTmRange r = turn && how == PART ? part : all;
      r.handle = x;
      const uint32_t made = xnTmTexJobs(t, &r, 0, j, n);
      if (made > n) stop("a part has more jobs than the whole");
      uint32_t k = 0;
      for (uint32_t q = 0; q < made; q++) if (!turn || j[q].level == (how == ONE)) j[k++] = j[q];
      if (!k) stop("no jobs for the second texture");
      execConvertSync(ex, j, k);
    }
    drain();
    for (uint32_t i = 0; turn && i < N; i++) @autoreleasepool {
      id<MTLTexture> m = (__bridge id<MTLTexture>)mtl(o[1][i]);
      size_t filled = 0, whole = 0;                    // of level 0, with PART
      for (uint32_t lv = 0; lv < levels; lv++) for (uint32_t s = 0; s < slices; s++) {
        uint32_t block, by = execFormatBytes(f.metal, 0, &block), lw = at_level(w, lv), lh = at_level(h, lv), ld = at_level(depth, lv);
        const size_t row = (size_t)((lw + block - 1) / block) * by, image = row * ((lh + block - 1) / block), size = image * ld;
        id<MTLBuffer> b = [dev newBufferWithLength:size options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [own commandBuffer];
        id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
        [e copyFromTexture:m sourceSlice:s sourceLevel:lv sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(lw, lh, ld) toBuffer:b destinationOffset:0 destinationBytesPerRow:row destinationBytesPerImage:image];
        [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted) stop("reading back failed");
        const uint64_t one_ = c->format == 71 || c->format == 72 ? 0xFFFFFFFF00000000ull : 0;   // reads 0 0 0 0
        const uint8_t *seen = b.contents;
        const int full = how == ONE && lv == 1, some = how == PART && !lv;
        if (some) whole += size;
        for (size_t q = 0; q < size; q++) {
          if (some && seen[q] == 0x5A) { filled++; continue; }
          if (seen[q] != (full ? 0x5A : (uint8_t)(one_ >> q % 8 * 8))) { bad[full]++; break; }
        }
      }
      if (how != PART) continue;
      if (!i) part_bytes = filled;
      CHECK(filled && filled < whole && filled == part_bytes, "%s: %zu of %zu bytes of level 0 are filled, in the first texture %zu", name_, filled, whole, part_bytes);
    }
    if (by_row) for (uint32_t r = row0; r < next_row; r++) execRowReleaseAfterQueued(ex, r);
    for (uint32_t i = 0; i < N; i++) execReleaseAfterQueued(ex, o[turn][i]);
    drain();
    places_empty(name_, s0.places);
    if (by_row) next_row = row0;
    cleared_least += N;
  }
  free(j);
  xnTmTexFree(t);
  static const char *const hows[] = {"one level filled", "nothing filled", "a part filled"};
  if (!met) FAIL("%s: NOT RUN: no place was used twice", name_);
  CHECK(!bad[0], "%s, %s: %u levels show old bytes where nothing was filled", name_, hows[how], bad[0]);
  CHECK(!bad[1], "%s: %u converted levels are wrong", name_, bad[1]);
  CHECK(!bad[2], "%s: %u of %u looks through a row are wrong", name_, bad[2], through);
  if (!quiet) printf("again: %s, %s, rows %d: %u of %u in a place used before, %u looks, footprint %llu MiB, %s\n", name_, hows[how], by_row, met, N, through, atomic_load(&mem_limit_foot) >> 20, fails != fails0 ? "WRONG" : "right");
  if (!fault) cases_ran++;
  if (fault) printf("  in a used place: %u; levels with old bytes: %u; converted levels wrong: %u\n", met, bad[0], bad[1]);
  CHECK(!atomic_load(&engine_faults), "%s: the engine reports %s", name_, engine_said);
} }

// What the clearing can't do must not get a place: it has storage of its own.
static void no_place(const char *name_, uint32_t metal, uint32_t type, uint32_t w, uint32_t h, uint32_t slices) { @autoreleasepool {
  const ExecHandle x = execTextureLazy(ex, &(ExecTextureDesc){.format = metal, .type = type, .usage = MTLTextureUsageShaderRead, .width = w, .height = h, .depth = 1, .levels = 1, .slices = slices, .samples = 1});
  if (!x) stop("no texture");
  execTexturePlace(x);
  if (!execTextureMaterialize(ex, x)) stop("no storage");
  id<MTLTexture> m = (__bridge id<MTLTexture>)mtl(x);
  CHECK(m && !m.heap, "%s lies in a shared heap", name_);
  if (!quiet) printf("no place: %s, %s\n", name_, m && !m.heap ? "right" : "WRONG");
  execReleaseAfterQueued(ex, x);
  drain();
  cases_ran++;
} }

// Small textures with storage of their own, which nothing of ours zeroes: does a new one show what an earlier one held? Many are filled,
// released, and made again after their tickets have ended. A measurement: Metal promises nothing, and does not say where a texture lies.
static uint32_t fresh_old, fresh_seen;
static void fresh(const char *name_, uint32_t metal, uint32_t type, uint32_t w, uint32_t h, uint32_t slices) { @autoreleasepool {
  enum { TURNS = 4 };
  uint32_t block = 0, old = 0, seen = 0;
  const int both = metal == MTLPixelFormatDepth32Float_Stencil8;                              // its depth is looked at
  const uint32_t by = both ? (block = 1, 4) : execFormatBytes(metal, 0, &block);
  const size_t row = (size_t)((w + block - 1) / block) * by, image = row * ((h + block - 1) / block), each = (image + 255) & ~(size_t)255;
  const uint32_t MANY = (uint32_t)MIN(256, (8ull << 20) / (each * slices));
  id<MTLBuffer> fill = [dev newBufferWithLength:each options:MTLResourceStorageModeShared], back = [dev newBufferWithLength:each * slices * MANY options:MTLResourceStorageModeShared];
  ExecHandle *x = calloc(MANY, sizeof *x);
  if (!fill || !back || !x) stop("no memory");
  memset(fill.contents, 0x5A, each);
  const MTLBlitOption opt = both ? MTLBlitOptionDepthFromDepthStencil : MTLBlitOptionNone;
  for (int turn = 0; turn < TURNS; turn++) @autoreleasepool {
    memset(back.contents, 0xA5, back.length);
    for (int filling = 0; filling < 2; filling++) {    // first the look at new ones, then they are filled for the next turn
      id<MTLCommandBuffer> cb = [own commandBuffer];
      id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
      for (uint32_t i = 0; i < MANY; i++) {
        if (!filling && !(x[i] = execTexture(ex, &(ExecTextureDesc){.format = metal, .type = type, .usage = MTLTextureUsageShaderRead, .width = w, .height = h, .depth = 1, .levels = 1, .slices = slices, .samples = 1}))) stop("no texture");
        id<MTLTexture> m = (__bridge id<MTLTexture>)mtl(x[i]);
        if (m.heap) stop("it should have storage of its own");
        for (uint32_t s = 0; s < slices; s++)
          if (filling) [e copyFromBuffer:fill sourceOffset:0 sourceBytesPerRow:row sourceBytesPerImage:image sourceSize:MTLSizeMake(w, h, 1) toTexture:m destinationSlice:s destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0) options:opt];
          else [e copyFromTexture:m sourceSlice:s sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(w, h, 1) toBuffer:back destinationOffset:(i * slices + s) * each destinationBytesPerRow:row destinationBytesPerImage:image options:opt];
      }
      [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
      if (cb.status != MTLCommandBufferStatusCompleted) stop("a copy failed");
    }
    for (uint32_t i = 0; turn && i < MANY * slices; i++) {
      const uint8_t *p = (const uint8_t *)back.contents + i * each;
      int is = 0;
      for (size_t q = 0; q < image && !is; q++) is = p[q] != 0;
      old += is, seen++;
    }
    for (uint32_t i = 0; i < MANY; i++) execReleaseAfterQueued(ex, x[i]);
    tick();                                            // a ticket after the release has ended: Metal has them back
    tick();
  }
  free(x);
  fresh_old += old, fresh_seen += seen;
  CHECK(!old, "own storage: %s: %u of %u new textures are not zero", name_, old, seen);
  if (!quiet) printf("own storage: %s: %u of %u new textures are not zero, footprint %llu MiB\n", name_, old, seen, atomic_load(&mem_limit_foot) >> 20);
  cases_ran++;
} }

static int test_main(int argc, char **argv) { @autoreleasepool {
  const int neg = argc > 1 && !strcmp(argv[1], "--neg");
  const char *lease = getenv("XN_GPU_LEASE_HELD"), *direct = getenv("XNATIVE_TM_DIRECT");
  if (!lease || strcmp(lease, "1") || argc > 2 || (argc == 2 && !neg)) { fprintf(stderr, "usage: XN_GPU_LEASE_HELD=1 [XNATIVE_TM_DIRECT=1] test_way4_gpu [--neg], through xn_lock.py gpu\n"); return 2; }
  dev = MTLCreateSystemDefaultDevice();
  if (!dev || ![dev supportsFamily:MTLGPUFamilyMetal4]) return 77;
  const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  memLimitStart(dev, 768);
  own = [dev newCommandQueue];
  NSData *lib = [NSData dataWithContentsOfFile:[[@(argv[0]) stringByDeletingLastPathComponent] stringByAppendingPathComponent:@"way4_check.metallib"]];
  if (!lib || !own) { fprintf(stderr, "no way4_check.metallib beside the program\n"); return MEM_LIMIT_BROKEN; }
  MemErr me = MEM_OK;
  static uint32_t pages[PAGES];
  if (!(mem = memCreateWithResidency((__bridge void *)dev, &me, 0))) return MEM_LIMIT_BROKEN;
  memSetGpuFallback(mem, 1);
  if (memReserve(mem, 0, (uint64_t)PAGES * MEM_PAGE, MEM_PAGE, MEM_LO, MEM_HI, &io) != MEM_OK || memPages(mem, PAGES, 1, pages) != MEM_OK) return MEM_LIMIT_BROKEN;
  for (uint32_t i = 1; i < PAGES; i++) pages[i] = pages[0] + i;
  if (memMap(mem, io, pages, PAGES, MEM_W) != MEM_OK) return MEM_LIMIT_BROKEN;
  ExecConfig ec = {.flags = EXEC_CHECK_FATAL, .queues = 2, .view_rows = 1024, .sampler_rows = 16, .ended = on_ended, .fault = on_fault};
  ExecErr ee = EXEC_OK;
  g_xn_levels_check = 1;
  if (!(ex = execCreate((__bridge void *)dev, mem, &ec, &ee))) return MEM_LIMIT_BROKEN;
  mem_limit_idle = limit_idle;
  execKernels(ex, texKernelSource());
  ExecOp op = {EXEC_OP_MAP, 0};
  ExecMap mp = {.va = io, .pages = PAGES};
  submit(&(ExecStream){.nops = 1, .ops = &op, .nmaps = 1, .maps = &mp, .npage_list = PAGES, .page_list = pages});
  drain();
  char why[160] = "";
  looker = execPipeline(ex, &(ExecPipelineDesc){.compute_lib = lib.bytes, .compute_bytes = lib.length, .group = {8, 8, 1}}, why);
  if (!looker) stop(why);
  id engine = (__bridge id)execDevOf(ex);
  Ivar iv = class_getInstanceVariable(object_getClass(engine), "mscViews");
  id<MTLBuffer> table = iv ? object_getIvar(engine, iv) : nil;
  if (!table) stop("the table of converted shaders was not found");
  msc_table = table.gpuAddress;
  if (!execPlacesStart(ex)) stop("no places");
  execLevelsDue(ex, say_due, NULL);
  const int on = direct && atoi(direct) == 1;
  for (int i = 0; on && i < 5000 && xnTmDirectState() == XN_TMD_STATE_CHECKING; i++) usleep(1000);
  if (on && xnTmDirectState() != XN_TMD_STATE_ON) stop("direct writing did not start");
  int rc = 0;
  if (neg) {
    quiet = 1;
    cases_due = FAULTS - 1;
    for (fault = 1; fault < FAULTS; fault++) {
      fails = 0;
      if (fault == FAULT_CLEAR) for (uint32_t how = ONE; how <= PART; how++) {
        const uint32_t f0 = fails;
        reused(&(Again){"planted", 28, MTLTextureType2D, 512, 512, 1, 1, 3, how, 1}, how == NONE);
        if (fails == f0) { fails = 0; break; }          // each of the three must find it
      }
      else one("planted", 98, 1024, 1024, 11, fault == FAULT_PART || fault == FAULT_DUE ? 2 : 1, 27);
      printf("%s %s (%u)\n", fails ? "found " : "MISSED", fault_name[fault], fails);
      rc |= !fails;
      cases_ran++;
    }
    fault = 0;
  } else {
    static const struct { const char *name; uint32_t format, w, h, levels, slices, mode; } shapes[] = {
      {"BC7 1024x1024", 98, 1024, 1024, 11, 1, 27}, {"BC1 2048x1024", 71, 2048, 1024, 12, 1, 27}, {"BC7 512x1024, 9 levels, 3 slices", 98, 512, 1024, 9, 3, 27},
      {"BC1 1024x1024, 9 levels, 2 slices", 71, 1024, 1024, 9, 2, 27}, {"BC7 1536x1024", 98, 1536, 1024, 9, 1, 27}, {"BC7 128x128", 98, 128, 128, 8, 1, 27}, {"BC1 128x64, 2 slices", 71, 128, 64, 8, 2, 27}, {"BC7 4096x2048, over 8 MiB", 98, 4096, 2048, 10, 1, 27}};
    // The game's cubes are 2D arrays with 6 slices for each; Metal's own cubes are here for the engine's sake.
    static const Again again[] = {
      {"BC7 128x128", 98, MTLTextureType2D, 128, 128, 1, 1, 3, ONE, 1},
      {"BC7 128x128", 98, MTLTextureType2D, 128, 128, 1, 1, 3, NONE, 1},
      {"BC7 130x70", 98, MTLTextureType2D, 130, 70, 1, 1, 3, ONE, 1},
      {"BC7 130x70", 98, MTLTextureType2D, 130, 70, 1, 1, 3, NONE, 1},
      {"BC1 128x64, 2 slices", 71, MTLTextureType2DArray, 128, 64, 1, 2, 3, ONE, 1},
      {"BC1 128x64, 2 slices", 71, MTLTextureType2DArray, 128, 64, 1, 2, 3, NONE, 1},
      {"RGBA8 256x256", 28, MTLTextureType2D, 256, 256, 1, 1, 3, ONE, 1},
      {"RGBA8 256x256", 28, MTLTextureType2D, 256, 256, 1, 1, 3, NONE, 1},
      {"RGBA8 100x60", 28, MTLTextureType2D, 100, 60, 1, 1, 3, ONE, 1},
      {"RGBA8 100x60", 28, MTLTextureType2D, 100, 60, 1, 1, 3, NONE, 1},
      {"RGBA8 64x64, 6 slices", 28, MTLTextureType2DArray, 64, 64, 1, 6, 3, ONE, 1},
      {"RGBA8 64x64, 6 slices", 28, MTLTextureType2DArray, 64, 64, 1, 6, 3, NONE, 1},
      {"BC7 64x64, 6 slices", 98, MTLTextureType2DArray, 64, 64, 1, 6, 3, ONE, 1},
      {"BC7 64x64, 6 slices", 98, MTLTextureType2DArray, 64, 64, 1, 6, 3, NONE, 1},
      {"RGBA16F 128x128", 10, MTLTextureType2D, 128, 128, 1, 1, 3, ONE, 1},
      {"RGBA16F 128x128", 10, MTLTextureType2D, 128, 128, 1, 1, 3, NONE, 1},
      {"RGBA32F 128x128", 2, MTLTextureType2D, 128, 128, 1, 1, 3, ONE, 1},
      {"RGBA32F 128x128", 2, MTLTextureType2D, 128, 128, 1, 1, 3, NONE, 1},
      {"R8 3D 64x64x16", 61, MTLTextureType3D, 64, 64, 16, 1, 3, ONE, 0},
      {"R8 3D 64x64x16", 61, MTLTextureType3D, 64, 64, 16, 1, 3, NONE, 0},
      {"RGBA8 cube 64", 28, MTLTextureTypeCube, 64, 64, 1, 6, 3, ONE, 0},
      {"RGBA8 cube 64", 28, MTLTextureTypeCube, 64, 64, 1, 6, 3, NONE, 0},
      {"RGBA8 cube array 64, 2 cubes", 28, MTLTextureTypeCubeArray, 64, 64, 1, 12, 3, ONE, 0},
      {"RGBA8 cube array 64, 2 cubes", 28, MTLTextureTypeCubeArray, 64, 64, 1, 12, 3, NONE, 0},
      {"BC7 cube 64", 98, MTLTextureTypeCube, 64, 64, 1, 6, 3, ONE, 0},
      {"BC7 cube 64", 98, MTLTextureTypeCube, 64, 64, 1, 6, 3, NONE, 0},
      {"BC7 3D 64x64x16", 98, MTLTextureType3D, 64, 64, 16, 1, 3, ONE, 0},
      {"BC7 3D 64x64x16", 98, MTLTextureType3D, 64, 64, 16, 1, 3, NONE, 0},
      {"BC7 128x128, one level", 98, MTLTextureType2D, 128, 128, 1, 1, 1, NONE, 1},
      {"RGBA8 256x256, one level", 28, MTLTextureType2D, 256, 256, 1, 1, 1, NONE, 1},
      {"RGBA8 512x256", 28, MTLTextureType2D, 512, 256, 1, 1, 3, PART, 0},
      {"BC7 512x512", 98, MTLTextureType2D, 512, 512, 1, 1, 3, PART, 0},
      {"RGBA16F 256x256", 10, MTLTextureType2D, 256, 256, 1, 1, 3, PART, 0},
      {"RGBA8 256x256, 2 slices", 28, MTLTextureType2DArray, 256, 256, 1, 2, 3, PART, 0},
      {"R8 3D 128x128x32", 61, MTLTextureType3D, 128, 128, 32, 1, 3, PART, 0}};
    static const struct { const char *name; uint32_t format, type, w, h, slices; } olds[] = {
      {"RGBA8 16x16", 70, MTLTextureType2D, 16, 16, 1}, {"RGBA8 32x32", 70, MTLTextureType2D, 32, 32, 1}, {"RGBA8 64x64", 70, MTLTextureType2D, 64, 64, 1},
      {"RGBA8 128x128", 70, MTLTextureType2D, 128, 128, 1}, {"RGBA8 256x256", 70, MTLTextureType2D, 256, 256, 1}, {"RGBA8 32x32, 6 slices", 70, MTLTextureType2DArray, 32, 32, 6},
      {"BC7 64x64", 152, MTLTextureType2D, 64, 64, 1}, {"RGBA8 1D 256", 70, MTLTextureType1D, 256, 1, 1}, {"RGBA8 1D 1024, 2 slices", 70, MTLTextureType1DArray, 1024, 1, 2},
      {"depth 32 with stencil 8, 64x64", MTLPixelFormatDepth32Float_Stencil8, MTLTextureType2D, 64, 64, 1}};
    cases_due = sizeof shapes / sizeof *shapes + 2 * (sizeof again / sizeof *again) + 3 + sizeof olds / sizeof *olds;
    for (uint32_t i = 0; i < sizeof shapes / sizeof *shapes; i++) {
      const uint32_t f0 = fails;
      const uint64_t s0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
      one(shapes[i].name, shapes[i].format, shapes[i].w, shapes[i].h, shapes[i].levels, shapes[i].slices, shapes[i].mode);
      cases_ran++;
      printf("%s: %s, %.0f ms\n", shapes[i].name, fails == f0 ? "right" : "WRONG", (double)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - s0) / 1e6);
    }
    char line[1536];                                   // of the textures made by level: among the others are kinds that are always copied
    xnTmDirectLine(line, sizeof line);
    for (uint32_t i = 0; i < sizeof again / sizeof *again; i++) for (int by_row = 0; by_row < 2; by_row++) { reused(&again[i], by_row); memory_back(again[i].name); }
    no_place("depth 32 with stencil 8", MTLPixelFormatDepth32Float_Stencil8, MTLTextureType2D, 128, 128, 1);
    no_place("RGBA8 1D 1024", MTLPixelFormatRGBA8Unorm, MTLTextureType1D, 1024, 1, 1);
    no_place("RGBA8 1D 1024, 2 slices", MTLPixelFormatRGBA8Unorm, MTLTextureType1DArray, 1024, 1, 2);
    for (uint32_t i = 0; i < sizeof olds / sizeof *olds; i++) fresh(olds[i].name, olds[i].format, olds[i].type, olds[i].w, olds[i].h, olds[i].slices), memory_back(olds[i].name);
    printf("waited %u times for released memory\n", gave_back);
    printf("own storage, all: %u of %u new textures are not zero (measured here, not promised by Metal)\n", fresh_old, fresh_seen);
    ExecLevelsStats ls;
    execLevelsStats(ex, &ls);
    CHECK(ls.no_clear == 1, "%llu textures of a format without clearing counted, not 1", ls.no_clear);
    CHECK(!ls.kept_young, "%llu textures released stay for good", ls.kept_young);
    CHECK(ls.cleared >= cleared_least, "only %llu of %llu textures were cleared", ls.cleared, cleared_least);
    uint64_t most_f3d = 0, most_ns = 0, most_n = 0;
    CHECK(execClearMost(ex, &most_f3d, &most_ns, &most_n) == (ls.cleared != 0) && most_n <= ls.cleared && most_ns <= ls.clear_ns, "the frame with the most clearing: %llu clears of %llu, %llu of %llu ns", most_n, ls.cleared, most_ns, ls.clear_ns);
    printf("%u steps, %u looks through rows, %.0f million texels, %.0f MiB of blocks compared; levels: finer %llu, coarser %llu, copied %.1f MiB, zeroed %.1f MiB, slowest %.2f ms\n", steps, looks,
           (double)texels / 1e6, (double)bytes_read / 1048576, ls.finer, ls.coarser, (double)ls.copied_bytes / 1048576, (double)ls.zero_bytes / 1048576, (double)ls.max_ns / 1e6);
    CHECK(ls.finer && ls.coarser && ls.moved && !ls.waiting, "the counters say nothing changed, or %llu still wait", ls.waiting);
    if (on) { printf("%s\n", line); CHECK(!strstr(line, " direct=0/") && !strstr(line, " copied=0/") == !!getenv("WAY4_SWITCH"), "jobs were copied, or with WAY4_SWITCH none"); }
    else CHECK(strstr(line, " direct=0/"), "jobs were written directly");
    rc = fails != 0;
  }
  static uint32_t none[PAGES];
  for (uint32_t i = 0; i < PAGES; i++) none[i] = MEM_NONE;
  submit(&(ExecStream){.nops = 1, .ops = &op, .nmaps = 1, .maps = &mp, .npage_list = PAGES, .page_list = none});
  drain();
  mem_limit_idle = NULL;
  execDestroy(ex); ex = NULL;
  memRelease(mem, io, (uint64_t)PAGES * MEM_PAGE);
  memFree(mem, pages[0], PAGES);
  memDestroy(mem);
  memLimitReport();
  rc |= cases_differ();
  printf("%s, %.1f s\n", rc ? "FAILED" : neg ? "ALL FAULTS FOUND" : "ALL RIGHT", (double)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0) / 1e9);
  return rc;
} }
// A crash says where, without a debugger: names and offsets of the program itself.
static void crashed(int sig, siginfo_t *si, void *ctx) {
  (void)ctx;
  void *at[48];
  char say[96];
  const int n = backtrace(at, 48), k = snprintf(say, sizeof say, "CRASH: signal %d at address %p\n", sig, si->si_addr);
  (void)!write(2, say, (size_t)k);
  backtrace_symbols_fd(at, n, 2);
  _exit(MEM_LIMIT_BROKEN);
}
int main(int argc, char **argv) {
  struct sigaction sa = {.sa_sigaction = crashed, .sa_flags = SA_SIGINFO | SA_RESETHAND};
  sigaction(SIGBUS, &sa, NULL); sigaction(SIGSEGV, &sa, NULL); sigaction(SIGABRT, &sa, NULL); sigaction(SIGTRAP, &sa, NULL);
  setvbuf(stdout, NULL, _IOLBF, 0);
  int rc = test_main(argc, argv);
  dev = nil; own = nil;                                // everything the test itself made is gone with its pool
  @autoreleasepool {
    const long long left = (long long)MTLCreateSystemDefaultDevice().currentAllocatedSize / 1048576;
    if (!rc && left > 16) { fprintf(stderr, "FAIL %lld MiB of Metal memory are left\n", left); rc = 1; } else printf("Metal memory left: %lld MiB\n", left);
  }
  return memLimitRc(rc);
}
