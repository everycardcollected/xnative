// Does a texture ever show bytes of another one? Every block of every texture carries a code that names the texture,
// the level and the block. Many textures of one size are made at once and take the slots of others, as when the camera moves on; those
// are made finer, moved, copied from or released meanwhile, and their memory goes to the next ones. All blocks are read on the GPU
// through the view rows alone. For a wrong block the test says whose bytes it shows and, when all work has ended, whether the
// texture itself holds them or only the row leads elsewhere.
//
//   test_tm_foreign N [M]   the seeds N to M - 1. A seed's rest by 4: 0 everything, 1 only new textures in new slots, 2 new textures in
//                           the slots of others, 3 the same with finer levels
// XNATIVE_TM_DIRECT and XNATIVE_ASYNC_COMPUTE as in the game; FOREIGN_SWITCH=1 changes direct writing by chance. Needs
// XN_GPU_LEASE_HELD=1; at most 3 GiB.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "mem.h"
#include "mem_limit.h"
#include "xn_ledger.h"
#include "tex.h"
#include "tex_internal.h"
#include "exec.h"
#include "exec_dev.h"
#include "xn_tm.h"
#include "xn_tm_direct.h"
#include "xn_tm_tex.h"

enum { LEVELS = 13, ROWS = 4, PAGES = 4096, SLOTS = 72, FLIGHTS = 96, SAY = 16, VIEW_ROWS = 65536, REGIONS = 512, FILLERS = 160 };
static const uint64_t LOOKS_AT = 240ull << 20, RAW_AT = 250ull << 20;
typedef struct { uint32_t level, x, y, w, h, id; } Patch;
typedef struct { uint32_t row, end, id, kind; Patch patch; uint32_t pad[2]; } Item;
typedef struct { uint64_t item_va, out_va; uint32_t reps, pad; } Look;
typedef struct { uint32_t level, block, got, want; float a[4], b[4]; } Bad;
typedef struct { uint32_t blocks, zero, wrong, told, first, pad[3]; Bad bad[24]; } Seen;
_Static_assert(sizeof(Item) == 48 && sizeof(Bad) == 48 && sizeof(Seen) == 32 + 24 * 48, "as in tm_foreign.metal");

static id<MTLDevice> dev;
static Mem *mem;
static Exec *ex;
static ExecHandle looker;
static uint64_t io, step, marks, rng, blocks_read;
static uint32_t next_row = 1, next_id = 1, fails, lasting, seed_now, looks_done, staged, waited, made, copies, told_now, told_last;
static uint32_t tally[2][3];                            // looks that failed, among other work and after it: another content, only empty blocks, the empty stand-in
static _Atomic uint32_t engine_faults;
static char engine_said[256];
static _Noreturn void stop(const char *what) { fprintf(stderr, "STOP: %s; engine: %s\n", what, engine_said); if (ex) { execGate(ex, 0); execDrain(ex); } _exit(MEM_LIMIT_BROKEN); }
static uint32_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return (uint32_t)(rng >> 16); }
static uint32_t blocks(uint32_t v, uint32_t m) { return ((v >> m ? v >> m : 1) + 3) / 4; }
static void on_ended(void *u, uint64_t t, int failed) { (void)u; (void)t; if (failed) atomic_fetch_add(&engine_faults, 1); }
static void on_fault(void *u, const char *name, const char *detail) {
  (void)u;
  if (!atomic_fetch_add(&engine_faults, 1)) snprintf(engine_said, sizeof engine_said, "%s: %s", name ? name : "?", detail ? detail : "");
}
static int limit_idle(uint64_t ns) { execGate(ex, 0); return execWaitIdleNoFault(ex, ns) || execIsDead(ex); }
static void *guest(uint64_t va, size_t n, int how) { uint64_t bad = 0; void *p = memHostBegin(mem, va, n, how, &bad); if (!p) stop("the guest's memory cannot be used"); return p; }

// textures
enum { BC1, BC3, BC5, BC7, KINDS };
static const char *const kind_name[KINDS] = {"BC1", "BC3", "BC5", "BC7"};
static const uint32_t dxgi[KINDS] = {71, 77, 83, 98};
typedef struct { uint32_t w, h, levels, kind, size; TexDesc d; TexLayout l; XnTmTex *t; uint32_t *where[LEVELS]; } Shape;
typedef struct { Shape *s; ExecHandle h, view[ROWS]; uint64_t va; uint32_t id, row[ROWS], shown; Patch patch; int patch_fresh, unsent; char said[SAY][96]; uint32_t nsaid; } T;
static T slot[SLOTS];
static struct { Shape *s; uint64_t born, gone; } known[256];     // what an id stands for
#define SAID(x, ...) do { char *_s = (x)->said[(x)->nsaid++ % SAY]; const int _n = snprintf(_s, 96, "%llu ", step); snprintf(_s + _n, 96 - (size_t)_n, __VA_ARGS__); } while (0)
static Shape shapes[16];
static uint32_t nshapes;

static void encode(uint32_t kind, uint32_t c, uint8_t out[16]) {
  uint64_t v[2] = {0};
  const uint64_t color = (uint64_t)c | 4ull << 32;                                              // texel 0 takes the first colour, texel 1 the second
  if (kind == BC1) v[0] = color;
  else if (kind == BC3) { v[0] = (c & 255) | (c >> 8 & 255) << 8; v[1] = color; }
  else if (kind == BC5) { v[0] = (c & 0xffff) | 8ull << 16; v[1] = c >> 16 | 8ull << 16; }
  else {                                                                                        // mode 6: seven bits and a last one that is set, two ends
    const uint64_t p = c & 0xffff, q = c >> 16;
    v[0] = 1ull << 6 | (p & 127) << 7 | (q & 127) << 14 | (p >> 7 & 127) << 21 | (q >> 7 & 127) << 28 | (p >> 14) << 35 | (q >> 14) << 42 | 0x3fffull << 49 | 1ull << 63;
    v[1] = 1ull | 15ull << 4;
  }
  memcpy(out, v, 16);
}
static int known_code(uint32_t c, uint32_t kind) {   // is c a code of a texture of that format?
  const uint32_t id = c & 255, m = c >> 8 & 15, b = c >> 12;
  const Shape *s = id ? known[id].s : NULL;
  return s && s->kind == kind && m < s->levels && b < blocks(s->w, m) * blocks(s->h, m);
}
static void whose(char *to, size_t n, const uint8_t raw[16], uint32_t size) {   // raw bytes
  uint64_t v[2] = {0};
  memcpy(v, raw, size);
  if (!v[0] && !v[1]) { snprintf(to, n, "zeros"); return; }
  for (uint32_t k = 0; k < KINDS; k++) {
    if ((k == BC1) != (size == 8)) continue;
    const uint32_t c = k == BC1 ? (uint32_t)v[0] : k == BC3 ? (uint32_t)v[1] : k == BC5 ? (uint32_t)(v[0] & 0xffff) | (uint32_t)(v[1] & 0xffff) << 16
      : (uint32_t)((v[0] >> 7 & 127) | (v[0] >> 21 & 127) << 7 | (v[0] >> 35 & 3) << 14) | (uint32_t)((v[0] >> 14 & 127) | (v[0] >> 28 & 127) << 7 | (v[0] >> 42 & 3) << 14) << 16;
    uint8_t again[16];
    encode(k, c, again);
    if (memcmp(again, raw, size) || !known_code(c, k)) continue;
    snprintf(to, n, "texture %u (%ux%u %s, made in step %llu%s) level %u block %u", c & 255, known[c & 255].s->w, known[c & 255].s->h, kind_name[k], known[c & 255].born, known[c & 255].gone ? ", released" : "", c >> 8 & 15, c >> 12);
    return;
  }
  snprintf(to, n, "bytes %016llx %016llx", v[0], v[1]);
}
static Shape *shape(uint32_t w, uint32_t h, uint32_t kind) {
  Shape *s = &shapes[nshapes++];
  char why[96] = "";
  *s = (Shape){.w = w, .h = h, .kind = kind, .size = kind == BC1 ? 8 : 16};
  for (s->levels = 1; MAX(w, h) >> s->levels; s->levels++) {}
  s->d = (TexDesc){.format = dxgi[kind], .dimension = 2, .width = w, .height = h, .depth = 1, .levels = s->levels, .slices = 1, .samples = 1, .mode = 27};
  if (s->levels > LEVELS || texLayout(&s->d, &s->l, why) != TEX_OK || !(s->t = xnTmTexMake(&s->d, why))) stop(why);
  // The layout is a permutation of blocks: numbered blocks in, and untiled, say where each one lies.
  uint8_t *in = calloc(1, s->l.bytes), *out = malloc((size_t)blocks(w, 0) * blocks(h, 0) * s->size);
  if (!in || !out) stop("no memory");
  for (uint64_t i = 0; i < s->l.bytes / s->size; i++) memcpy(in + i * s->size, &(uint32_t){(uint32_t)i}, 4);
  for (uint32_t m = 0; m < s->levels; m++) {
    const uint32_t k = blocks(w, m) * blocks(h, m);
    if (texUntile(&s->d, &s->l, 0, m, in, out, (size_t)blocks(w, m) * s->size) != TEX_OK || !(s->where[m] = malloc(k * 4))) stop("texUntile");
    for (uint32_t i = 0; i < k; i++) memcpy(&s->where[m][i], out + (size_t)i * s->size, 4);
  }
  free(in); free(out);
  return s;
}
// The game's memory: a part goes to the next texture of its size once all work has ended.
static struct { uint64_t va, bytes; int state; } region[REGIONS];   // 1 in use, 2 released, 0 free
static uint32_t nregions;
static uint64_t region_end;
static uint64_t take_region(uint64_t bytes) {
  bytes = (bytes + 65535) & ~65535ull;
  uint32_t n = 0, pick = 0;
  for (uint32_t i = 0; i < nregions; i++) if (!region[i].state && region[i].bytes == bytes && rnd() % ++n == 0) pick = i;
  if (n) { region[pick].state = 1; return region[pick].va; }
  if (nregions == REGIONS || region_end + bytes > io + LOOKS_AT) return 0;
  region[nregions].va = region_end; region[nregions].bytes = bytes; region[nregions++].state = 1;
  region_end += bytes;
  return region_end - bytes;
}
static uint32_t from(const T *x, uint32_t m) { return ((1u << x->s->levels) - 1) & ~((1u << m) - 1); }
typedef struct { GpuConvertJob *j; uint32_t n, cap; } Jobs;
static void add_jobs(Jobs *to, const T *x, uint32_t mask, int part) {   // part: 0 all bytes, 1 the first half of each level's, 2 the second
  XnTmMip mip[LEVELS * 2];
  const uint32_t nm = xnTmTexMips(x->s->t, mip, LEVELS * 2), n0 = to->n;
  uint32_t k = n0;
  for (uint32_t i = 0; i < nm; i++) {
    if (!(mask >> mip[i].mip & 1)) continue;
    const uint64_t mid = mip[i].at + mip[i].bytes / 2 / 65536 * 65536;
    const XnTmRange r = {.id = x->id, .handle = x->h, .va = x->va, .lo = part == 2 ? mid : mip[i].at, .hi = part == 1 ? mid : mip[i].at + mip[i].bytes, .mips = 1u << mip[i].mip};
    if (r.lo >= r.hi) continue;
    const uint32_t n = xnTmTexJobs(x->s->t, &r, 0, NULL, 0);
    if (k + n > to->cap && !(to->j = realloc(to->j, (to->cap = (k + n) * 2) * sizeof *to->j))) stop("no memory");
    k += xnTmTexJobs(x->s->t, &r, 0, to->j + k, n);
  }
  for (uint32_t i = n0; i < k; i++) if (mask >> to->j[i].level & 1) to->j[to->n++] = to->j[i];   // the small levels share their bytes
}
// Way 2 is DirectStorage's: a look need not wait for it until the game hears that its request is done (ds_told in xnative_run.m), and only
// then may the game look at it.
static int early;
static void tell_early(void) { if (early) execPromoteDsEarlyHw2(ex, 1); early = 0; }
static void send(Jobs *b, uint32_t way) {
  if (!b->n) return;
  if (getenv("FOREIGN_SWITCH")) __atomic_store_n(&g_xn_tm_direct_ask, rnd() & 1, __ATOMIC_RELAXED);
  memLimitCheck();
  if (way == 0) execConvertMaintUpload(ex, b->j, b->n); else if (way == 1) execConvertMaintRevive(ex, b->j, b->n);
  else if (way == 2) { execConvertMaintEarlyRo(ex, b->j, b->n); early = 1; } else execConvertAsyncOnQueue(ex, 0, b->j, b->n, NULL, NULL);
  b->n = 0;
}
static int make(T *x, Shape *s, uint32_t first) {
  const uint64_t va = take_region(s->l.bytes);
  if (!va) return 0;
  for (uint32_t i = 0; known[next_id].s && !known[next_id].gone && i < 255; i++) next_id = next_id % 255 + 1;
  *x = (T){.s = s, .va = va, .id = next_id, .shown = first};
  next_id = next_id % 255 + 1;
  known[x->id].s = s; known[x->id].born = step; known[x->id].gone = 0;
  uint8_t *p = guest(va, s->l.bytes, MEM_W);
  for (uint32_t m = 0; m < s->levels; m++) for (uint32_t i = 0, n = blocks(s->w, m) * blocks(s->h, m); i < n; i++) {
    uint8_t b[16];
    encode(s->kind, x->id | m << 8 | i << 12, b);
    memcpy(p + (size_t)s->where[m][i] * s->size, b, s->size);
  }
  memHostEnd(mem, va, s->l.bytes);
  TexFormat f; char why[96];
  if (texFormat(s->d.format, &f, why) != TEX_OK) stop(why);
  const ExecTextureDesc td = {.format = f.metal, .type = MTLTextureType2D, .usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView, .width = s->w, .height = s->h, .depth = 1, .levels = s->levels, .slices = 1, .samples = 1};
  x->h = execTextureLazyByLevel(ex, &td);
  if (!x->h && (x->h = execTextureLazy(ex, &td))) execTexturePlace(x->h);
  if (!x->h) stop("no texture");
  for (uint32_t b = 0; b < ROWS; b++) {
    x->view[b] = b ? execTextureView(ex, x->h, f.metal, b, s->levels - b, 0, 1) : 0;
    x->row[b] = next_row++;
    if (next_row >= VIEW_ROWS || (b && !x->view[b]) || !execViewRow(ex, x->row[b], 1, b ? x->view[b] : x->h, 0, 0, 0)) stop("no row");
  }
  SAID(x, "made, handle %u, row %u, from level %u on", x->h, x->row[first], first);
  execTextureFirst(ex, x->h, first, 0);
  made++;
  return 1;
}
static void release_now(T *x) {
  for (uint32_t k = 0; k < ROWS; k++) { execRowReleaseAfterQueued(ex, x->row[k]); if (x->view[k]) execReleaseAfterQueued(ex, x->view[k]); }
  execReleaseAfterQueued(ex, x->h);
  for (uint32_t i = 0; i < nregions; i++) if (region[i].va == x->va) region[i].state = 2;
  known[x->id].gone = step + 1;
  x->h = 0;
}
static int looked_at(const T *x, uint32_t below);
// A game may take a texture and its descriptors away only when no submitted work can still read them. Until then they wait here.
// FOREIGN_EARLY_RELEASE=1 does what no game may do: the engine then drops the row changes that the queued looks were waiting for.
static T later[1024];
static uint32_t nlater, put_off;
static void release_ended(void) {
  uint32_t keep = 0;
  for (uint32_t i = 0; i < nlater; i++) { if (looked_at(&later[i], LEVELS + 1)) later[keep++] = later[i]; else release_now(&later[i]); }
  nlater = keep;
}
static void release(T *x) {
  if (!x->h) return;
  if (getenv("FOREIGN_EARLY_RELEASE") || !looked_at(x, LEVELS + 1)) { release_now(x); return; }
  if (nlater == 1024) stop("too many textures wait for their looks");
  later[nlater++] = *x; put_off++;
  x->h = 0;
}
// The descriptor of x's level `to` takes a slot that showed `old_row`: as gfx_desc.c does it.
static void into_slot(T *x, uint32_t to, uint32_t old_row, uint32_t old_id) {
  const int wait = execTexUploadNeedsWait(ex, x->h), ok = wait && old_row && execStageViewRowForUpload(ex, x->h, x->row[to], 1, old_row, 1, 0);
  if (wait && old_row && !ok) { execGate(ex, 0); (void)execWaitTexPublication(ex, x->h); }
  SAID(x, "row %u into a slot that showed row %u of texture %u, %s", x->row[to], old_row, old_id, ok ? "staged" : wait && old_row ? "after waiting" : "at once");
  staged += ok != 0; waited += wait && old_row && !ok;
  x->shown = to;
}

// looks
static void free_stream(ExecStream *s, void *ctx) { (void)ctx; free(s); }
static void submit(uint32_t q, ExecStream *s) { memLimitCheck(); tell_early(); s->version = EXEC_VERSION; if (!execSubmit(ex, q, s)) stop("a submit was refused"); }
static struct { uint64_t mark, step; uint32_t queue; int last; T x; T *at; } flight[FLIGHTS];
static uint64_t look_va(uint32_t f) { return io + LOOKS_AT + f * 16384ull; }
static void raw_level(const T *x, uint32_t m, uint8_t *to, uint32_t bytes) {
  struct { ExecStream s; ExecOp op; ExecCopy c; } *c = calloc(1, sizeof *c);
  if (!c) stop("no memory");
  c->op = (ExecOp){EXEC_OP_COPY, 0};
  c->c = (ExecCopy){.kind = EXEC_COPY_FROM_TEXTURE, .from_texture = x->h, .from_level = (uint16_t)m, .to_va = io + RAW_AT, .bytes = bytes, .row_bytes = blocks(x->s->w, m) * x->s->size,
                    .size = {MAX(x->s->w >> m, 1), MAX(x->s->h >> m, 1), 1}};
  c->s = (ExecStream){.nops = 1, .ops = &c->op, .ncopies = 1, .copies = &c->c, .done = free_stream};
  submit(0, &c->s);
  execDrain(ex);
  memcpy(to, guest(io + RAW_AT, bytes, MEM_R), bytes);
  memHostEnd(mem, io + RAW_AT, bytes);
}
static void judge(uint32_t f) {
  static Seen o;
  memcpy(&o, guest(look_va(f) + 4096, sizeof o, MEM_R), sizeof o);
  memHostEnd(mem, look_va(f) + 4096, sizeof o);
  looks_done++; blocks_read += o.blocks;
  const T *x = &flight[f].x;
  if (o.blocks && !o.zero && !o.wrong && (o.first & 255) >= x->shown) return;
  fails++; lasting += flight[f].last;
  tally[flight[f].last][o.wrong ? 0 : o.zero ? 1 : 2]++;
  if (flight[f].last ? told_last++ >= 8 : told_now++ >= 5) return;
  printf("FAIL seed %u, step %llu, queue %u, %s: texture %u (%ux%u %s, handle %u) from level %u on: %u blocks, %u empty, %u wrong; the row shows %u levels from %u on\n", seed_now, flight[f].step, flight[f].queue,
         flight[f].last ? "ALL WORK HAS ENDED" : "among other work", x->id, x->s->w, x->s->h, kind_name[x->s->kind], x->h, x->shown, o.blocks, o.zero, o.wrong, o.first >> 8, o.first & 255);
  for (uint32_t i = 0; i < MIN(o.told, 5); i++) {
    const Bad *b = &o.bad[i];
    const uint32_t w = blocks(x->s->w, b->level);
    char own[200] = "", raw[200] = "";
    if (!b->a[0] && !b->a[1] && !b->b[0] && !b->b[1]) snprintf(own, sizeof own, "zeros");
    else if (known_code(b->got, x->s->kind)) { uint8_t e[16]; encode(x->s->kind, b->got, e); whose(own, sizeof own, e, x->s->size); }
    else snprintf(own, sizeof own, "no code of its format (%.3f %.3f %.3f %.3f)", b->a[0], b->a[1], b->a[2], b->a[3]);
    if (flight[f].last && x->h && b->level < x->s->levels) {
      static uint8_t *all;
      if (!all && !(all = malloc(4 << 20))) stop("no memory");
      raw_level(x, b->level, all, w * blocks(x->s->h, b->level) * x->s->size);
      whose(raw, sizeof raw, all + (size_t)(b->block % (w * blocks(x->s->h, b->level))) * x->s->size, x->s->size);
    }
    printf("     level %u block %u,%u shows %s%s%s\n", b->level, b->block % w, b->block / w, own, *raw ? "; the texture itself holds " : "", raw);
  }
  const T *now = flight[f].at->id == x->id ? flight[f].at : x;
  for (uint32_t s = now->nsaid > SAY ? now->nsaid - SAY : 0; s < now->nsaid; s++) printf("       %s\n", now->said[s % SAY]);
}
static int look_ended(uint32_t f) {
  if (!flight[f].mark) return 1;
  uint64_t got;
  memcpy(&got, guest(look_va(f) + 8192, 8, MEM_R), 8);
  memHostEnd(mem, look_va(f) + 8192, 8);
  if (got != flight[f].mark) return 0;
  judge(f);
  flight[f].mark = 0;
  return 1;
}
static void drain(void) {
  execGate(ex, 0);
  execDrain(ex);
  for (uint32_t f = 0; f < FLIGHTS; f++) if (!look_ended(f)) stop("a look has not ended");
  if (nlater) { release_ended(); execDrain(ex); }
  for (uint32_t i = 0; i < nregions; i++) if (region[i].state == 2) region[i].state = 0;
  for (uint32_t i = 0; i < SLOTS; i++) slot[i].patch_fresh = 0;
}
static void look(uint32_t q, T *x, uint32_t reps, int last) {
  uint32_t f = FLIGHTS;
  if (x->patch_fresh) q = 0;                            // what queue 0 copied, queue 1 may read only after a fence
  for (uint32_t i = 0; f == FLIGHTS; i = (i + 1) % FLIGHTS) { if (look_ended(i)) f = i; else if (i == FLIGHTS - 1) { execGate(ex, 0); usleep(50); } }
  flight[f].mark = ++marks; flight[f].step = step; flight[f].queue = q; flight[f].last = last; flight[f].x = *x; flight[f].at = x;
  uint8_t *p = guest(look_va(f), 16384, MEM_W);
  memset(p, 0, 8200);
  *(Item *)p = (Item){.row = x->row[x->shown], .end = x->s->levels, .id = x->id, .kind = x->s->kind, .patch = x->patch};
  memHostEnd(mem, look_va(f), 16384);
  uint32_t total = 0;
  for (uint32_t m = x->shown; m < x->s->levels; m++) total += blocks(x->s->w, m) * blocks(x->s->h, m);
  struct { ExecStream s; ExecOp op[2]; ExecDispatch d; ExecBind b; ExecLabel l; _Alignas(256) uint8_t up[256]; } *m = NULL;
  if (posix_memalign((void **)&m, 256, sizeof *m)) stop("no memory");
  memset(m, 0, sizeof *m);
  const Look lk = {look_va(f), look_va(f) + 4096, reps, 0};
  memcpy(m->up, &lk, sizeof lk);
  m->op[0] = (ExecOp){EXEC_OP_DISPATCH, 0}; m->op[1] = (ExecOp){EXEC_OP_LABEL, 0};
  m->b.compute = (ExecStageData){.user_at = 0, .user_words = sizeof lk / 4};
  m->d = (ExecDispatch){.pipeline = looker, .bind = 0, .count = {128, (total / 1024 + 8) / 8, reps}};
  m->l = (ExecLabel){.va = look_va(f) + 8192, .value = marks, .bytes = 8};
  m->s = (ExecStream){.nops = 2, .ops = m->op, .ndispatches = 1, .dispatches = &m->d, .nbinds = 1, .binds = &m->b, .nlabels = 1, .labels = &m->l, .upload = m->up, .upload_bytes = 256, .done = free_stream};
  submit(q, &m->s);
}
static void check_all(void) { drain(); for (uint32_t i = 0; i < SLOTS; i++) if (slot[i].h) look(i & 1, &slot[i], 1, 1); drain(); }

// what else goes on
static ExecHandle filler[FILLERS];   // textures nobody looks at: when they go, heaps are nearly empty and the rest moves
static void fillers(uint32_t n, uint32_t of_ten) {
  const ExecTextureDesc td = {.format = MTLPixelFormatRGBA8Unorm, .type = MTLTextureType2D, .usage = MTLTextureUsageShaderRead, .width = 512, .height = 512, .depth = 1, .levels = 1, .slices = 1, .samples = 1};
  for (uint32_t i = 0; i < FILLERS; i++) {
    if (filler[i]) { if (rnd() % 10 < of_ten) { execReleaseAfterQueued(ex, filler[i]); filler[i] = 0; } continue; }
    if (!n) continue;
    n--;
    if (!(filler[i] = execTextureLazy(ex, &td))) stop("no texture");
    execTexturePlace(filler[i]);
    if (!execTextureMaterialize(ex, filler[i])) stop("no storage");
  }
}
static int looked_at(const T *x, uint32_t below) { int n = 0; for (uint32_t f = 0; f < FLIGHTS; f++) n |= !look_ended(f) && flight[f].x.h == x->h && flight[f].x.shown < below; return n; }
// half: only the first half of the bytes; the caller sends the rest of the levels it returns.
static uint32_t finer(T *x, uint32_t to, int half) {
  static Jobs b;
  const uint32_t was = x->shown, mask = from(x, to) & ~from(x, was);
  execTextureFirst(ex, x->h, to, 0);
  const uint32_t way = rnd() % 3;
  if (half) add_jobs(&b, x, mask, 1);
  else if (rnd() % 3 == 0) { add_jobs(&b, x, mask, 1); send(&b, way); add_jobs(&b, x, mask, 2); } else add_jobs(&b, x, mask, 0);
  send(&b, way);
  SAID(x, "level %u named, %s queued", to, half ? "its first half" : "all");
  into_slot(x, to, x->row[was], x->id);
  return mask;
}
// Small work of another texture and on both queues, so that conversions before and after it are not made one batch.
static void between(void) {
  static Jobs b;
  for (int i = 0; i < 2; i++) { T *y = &slot[rnd() % SLOTS]; if (y->h && !y->unsent) look((uint32_t)i, y, 1, 0); }
  T *y = &slot[rnd() % SLOTS];
  const uint32_t m = y->h ? y->s->levels - 1 : 0;
  if (y->h && !y->unsent && !(y->patch.id && y->patch.level == m)) { add_jobs(&b, y, 1u << m, 0); send(&b, rnd() % 4); }
}
// As many as `n` new textures of one shape, or of two that only differ in format, all filled together.
static void many(uint32_t n, Shape *a, Shape *b2, int in_use) {
  static Jobs b;
  static T fresh[SLOTS], old[SLOTS];
  uint32_t at[SLOTS], k = 0;
  for (uint32_t i = 0; i < SLOTS && k < n; i++) {
    const uint32_t s = (i * 7 + (uint32_t)step * 5) % SLOTS;
    if ((slot[s].h != 0) != in_use) continue;
    if (!make(&fresh[k], rnd() & 1 ? a : b2, rnd() % 3 ? 0 : rnd() % ROWS)) break;
    at[k++] = s;
  }
  const int one_each = rnd() % 4 == 0, split = rnd() % 2, held = rnd() % 3 == 0;
  const uint32_t way = rnd() % 4 ? 1 : 0;
  if (held) execGate(ex, 1);                            // as while the executor is busy
  for (uint32_t i = 0; i < k; i++) { add_jobs(&b, &fresh[i], from(&fresh[i], fresh[i].shown), split); if (one_each) send(&b, way); }
  send(&b, way);
  for (uint32_t i = 0; i < k; i++) {
    T *x = &slot[at[i]];
    old[i] = *x;
    *x = fresh[i];
    x->unsent = split;                                  // half of its conversions: nobody has the right to look yet
    into_slot(x, x->shown, old[i].h ? old[i].row[old[i].shown] : 0, old[i].h ? old[i].id : 0);
  }
  // What the slots showed before is still changed while the new rows show it, and is then released. Its Metal texture is made anew with
  // the first half of the finer levels; its rows change behind the second, which comes after the new textures are complete.
  uint32_t rest[SLOTS] = {0};
  for (uint32_t i = 0; i < k; i++) if (old[i].h && seed_now % 4 != 2 && old[i].shown && rnd() % 4) {
    const int half = rnd() % 4 != 0;
    const uint32_t mask = finer(&old[i], rnd() % old[i].shown, half);
    if (half) rest[i] = mask;
  }
  if (rnd() % 4) between();
  if (split) { for (uint32_t i = 0; i < k; i++) { add_jobs(&b, &slot[at[i]], from(&slot[at[i]], slot[at[i]].shown), 2); if (one_each) send(&b, way); } send(&b, way); }
  for (uint32_t i = 0; i < k; i++) slot[at[i]].unsent = 0;
  if (rnd() % 4) between();
  const uint32_t q = rnd() % 3;                         // 1: on queue 1 alone, so before anything on queue 0
  for (uint32_t i = 0; i < k; i++) if (rnd() % 2) look(q == 2 ? rnd() & 1 : q, &slot[at[i]], 1, 0);
  if (rnd() % 3 == 0) { execGate(ex, 0); usleep(rnd() % 8000); }
  for (uint32_t i = 0; i < k; i++) {
    if (rest[i]) { add_jobs(&b, &old[i], rest[i], 2); if (rnd() & 1) send(&b, rnd() % 3); }
    if (rnd() % 3 == 0 && !b.n) release(&old[i]);
  }
  send(&b, rnd() % 3);
  if (rnd() & 1) between();
  for (uint32_t i = 0; i < k; i++) if (rnd() % 3 == 0) look(q == 2 ? rnd() & 1 : q, &slot[at[i]], 1, 0);
  for (uint32_t i = 0; i < k; i++) release(&old[i]);
  execGate(ex, 0);
}
// A part of a level, from the same place in another texture of the shape, so that the block numbers stay right. Often a finer level is
// queued just before or after, so that the texture is made anew around the copy.
static void copy(T *to) {
  const T *src = NULL;
  for (uint32_t i = 0, n = 0; i < SLOTS; i++) if (&slot[i] != to && slot[i].h && slot[i].s == to->s && !slot[i].patch.id && rnd() % ++n == 0) src = &slot[i];
  if (!src || to->patch.id) return;
  const uint32_t m = MAX(to->shown, src->shown) + rnd() % 2;
  if (m >= to->s->levels || (to->s->w >> m) < 32) return;
  for (uint32_t f = 0; f < FLIGHTS; f++) if (!look_ended(f) && flight[f].queue == 1 && flight[f].x.h == to->h) return;   // queue 1 is not ordered with the copy
  const uint32_t bw = blocks(to->s->w, m), bh = blocks(to->s->h, m), px = rnd() % bw, py = rnd() % bh, pw = 1 + rnd() % (bw - px), ph = 1 + rnd() % (bh - py);
  if (to->shown && rnd() % 2) (void)finer(to, rnd() % to->shown, 0);
  struct { ExecStream s; ExecOp op; ExecCopy c; } *c = calloc(1, sizeof *c);
  if (!c) stop("no memory");
  c->op = (ExecOp){EXEC_OP_COPY, 0};
  c->c = (ExecCopy){.kind = EXEC_COPY_TEXTURE, .from_texture = src->h, .to_texture = to->h, .from_level = (uint16_t)m, .to_level = (uint16_t)m, .from_origin = {px * 4, py * 4, 0}, .to_origin = {px * 4, py * 4, 0}, .size = {pw * 4, ph * 4, 1}};
  c->s = (ExecStream){.nops = 1, .ops = &c->op, .ncopies = 1, .copies = &c->c, .done = free_stream};
  submit(0, &c->s);
  to->patch = (Patch){m, px, py, pw, ph, src->id}; to->patch_fresh = 1;
  copies++;
  SAID(to, "level %u, %ux%u blocks at %u,%u copied from texture %u", m, pw, ph, px, py, src->id);
  if (to->shown && rnd() % 2) (void)finer(to, rnd() % to->shown, 0);
}
static void random_run(uint32_t seed, uint32_t steps) { @autoreleasepool {
  static Jobs b;
  const uint32_t only = seed % 4, f0 = fails, m0 = made, s0 = staged, w0 = waited, c0 = copies, d0 = looks_done;
  ExecLevelsStats a, z;
  execLevelsStats(ex, &a);
  seed_now = seed; told_now = told_last = 0;
  memset(tally, 0, sizeof tally);
  rng = 0x9E3779B97F4A7C15ull * (seed + 1);
  execPlacesMoveEvery(ex, only == 0);
  for (uint32_t n = 0; n < steps; n++) @autoreleasepool {
    step++;
    release_ended();
    if (nlater > 120) drain();                            // there are 255 ids
    T *x = &slot[rnd() % SLOTS];
    const uint32_t what = rnd() % 16;
    uint32_t used = 0;
    for (uint32_t i = 0; i < SLOTS; i++) used += slot[i].h != 0;
    if (what < 4 || !used) {
      Shape *s = &shapes[rnd() % nshapes], *pair = &shapes[(uint32_t)(s - shapes) ^ 1];
      if (only == 1 || used < SLOTS / 2) {
        if (only == 1) for (uint32_t i = 0; i < SLOTS; i++) if (slot[i].h && rnd() % 3) release(&slot[i]);
        many(8 + rnd() % (SLOTS - 8), s, pair, 0);
      } else many(4 + rnd() % 40, s, pair, 1);
    } else if (what < 8) { for (uint32_t i = 0; i < 12; i++) { T *y = &slot[rnd() % SLOTS]; if (y->h) look(rnd() & 1, y, 1 + (rnd() % 6 == 0) * 20, 0); }
    } else if (what < 10 && (only == 0 || only == 3)) { for (int i = 0; i < 4; i++) { T *y = &slot[rnd() % SLOTS]; if (y->h && y->shown) (void)finer(y, rnd() % y->shown, 0); }
    } else if (what == 10 && only == 0 && x->h && !x->patch.id) {
      const uint32_t to = 1 + rnd() % (ROWS - 1);
      if (to > x->shown && !looked_at(x, to)) { SAID(x, "gives back all before level %u", to); execTextureFirst(ex, x->h, to, 1); x->shown = to; }
    } else if (what == 11 && x->h) {   // the game writes the same bytes again
      const uint32_t m = x->shown + rnd() % 3;
      if (m < x->s->levels && !(x->patch.id && x->patch.level == m)) { add_jobs(&b, x, 1u << m, (int)(rnd() % 3)); send(&b, only ? rnd() % 3 : rnd() % 4); SAID(x, "level %u, part, written again", m); }
    } else if (what == 12 && only == 0) { fillers(rnd() % 60, rnd() % 10); execPlacesLook(ex);
    } else if (what == 13 && only == 0) { for (int i = 0; i < 16; i++) { T *y = &slot[rnd() % SLOTS]; if (y->h) copy(y); }
    } else if (what == 14 && only == 0 && x->h) release(x);
    else { execPlacesLook(ex); (void)xnLedgerCommit(memLedger(mem), XN_LEDGER_COMMIT_SHUTDOWN); if (rnd() % 3 == 0) check_all(); else if (rnd() & 1) drain(); }
    if (atomic_load(&engine_faults)) stop("the engine reports a fault");
  }
  check_all();
  execPlacesMoveEvery(ex, 0);
  for (uint32_t i = 0; i < SLOTS; i++) release(&slot[i]);
  fillers(0, 10);
  drain();
  execLevelsStats(ex, &z);
  static const char *const kind[] = {"everything", "new slots", "slots of others", "slots of others, finer levels"};
  printf("seed %u: %u textures were taken away later, because a look could still read them\n", seed, put_off); put_off = 0;
  printf("seed %u, %s: %s (%u of %u looks failed; among other work: %u another content, %u empty, %u the stand-in; for good: %u another content, %u empty, %u the stand-in; %u textures made, %u rows staged, %u waited, %u copies; finer %llu, coarser %llu, moved %llu)\n", seed, kind[only],
         fails != f0 ? "WRONG" : "right", fails - f0, looks_done - d0, tally[0][0], tally[0][1], tally[0][2], tally[1][0], tally[1][1], tally[1][2], made - m0, staged - s0, waited - w0, copies - c0, z.finer - a.finer, z.coarser - a.coarser, z.moved - a.moved);
} }

static int test_main(int argc, char **argv) { @autoreleasepool {
  const char *lease = getenv("XN_GPU_LEASE_HELD"), *direct = getenv("XNATIVE_TM_DIRECT");
  if (!lease || strcmp(lease, "1") || argc < 2) { fprintf(stderr, "usage: XN_GPU_LEASE_HELD=1 test_tm_foreign seed [end], through xn_lock.py gpu\n"); return 2; }
  dev = MTLCreateSystemDefaultDevice();
  if (!dev || ![dev supportsFamily:MTLGPUFamilyMetal4]) return 77;
  memLimitStart(dev, 3072);
  NSData *lib = [NSData dataWithContentsOfFile:[[@(argv[0]) stringByDeletingLastPathComponent] stringByAppendingPathComponent:@"tm_foreign.metallib"]];
  if (!lib) { fprintf(stderr, "no tm_foreign.metallib beside the program\n"); return MEM_LIMIT_BROKEN; }
  MemErr me = MEM_OK;
  static uint32_t pages[PAGES], none[PAGES];
  if (!(mem = memCreateWithResidency((__bridge void *)dev, &me, 0))) return MEM_LIMIT_BROKEN;
  memSetGpuFallback(mem, 1);
  if (memReserve(mem, 0, (uint64_t)PAGES * MEM_PAGE, MEM_PAGE, MEM_LO, MEM_HI, &io) != MEM_OK || memPages(mem, PAGES, 1, pages) != MEM_OK) return MEM_LIMIT_BROKEN;
  for (uint32_t i = 0; i < PAGES; i++) { pages[i] = pages[0] + i; none[i] = MEM_NONE; }
  if (memMap(mem, io, pages, PAGES, MEM_W) != MEM_OK) return MEM_LIMIT_BROKEN;
  region_end = io;
  ExecConfig ec = {.flags = EXEC_CHECK_FATAL, .queues = 8, .view_rows = VIEW_ROWS, .sampler_rows = 16, .ended = on_ended, .fault = on_fault};   // queues: as xnative_run
  ExecErr ee = EXEC_OK;
  if (!(ex = execCreate((__bridge void *)dev, mem, &ec, &ee))) return MEM_LIMIT_BROKEN;
  mem_limit_idle = limit_idle;
  execSetQueueType(ex, 1, EXEC_QUEUE_COMPUTE);
  execKernels(ex, texKernelSource());
  ExecOp op = {EXEC_OP_MAP, 0};
  ExecMap mp = {.va = io, .pages = PAGES};
  submit(0, &(ExecStream){.nops = 1, .ops = &op, .nmaps = 1, .maps = &mp, .npage_list = PAGES, .page_list = pages});
  execDrain(ex);
  char why[160] = "";
  looker = execPipeline(ex, &(ExecPipelineDesc){.compute_lib = lib.bytes, .compute_bytes = lib.length, .group = {8, 8, 1}}, why);
  if (!looker) stop(why);
  if (!execPlacesStart(ex)) stop("no places");
  const int on = direct && atoi(direct) == 1;
  for (int i = 0; on && i < 5000 && xnTmDirectState() == XN_TMD_STATE_CHECKING; i++) usleep(1000);
  if (on && xnTmDirectState() != XN_TMD_STATE_ON) stop("direct writing did not start");
  // Pairs: the same size, another format.
  for (uint32_t w = 256; w <= 1024; w *= 2) { shape(w, w, BC7); shape(w, w, BC5); shape(w, w, BC1); shape(w, w, BC3); }
  const uint32_t lo = (uint32_t)atoi(argv[1]), hi = argc > 2 ? (uint32_t)atoi(argv[2]) : lo + 1;
  for (uint32_t s = lo; s < hi; s++) random_run(s, 120);
  char line[1536];
  xnTmDirectLine(line, sizeof line);
  if (on) printf("%s\n", line);
  if (atomic_load(&engine_faults)) { printf("FAIL the engine reports %s\n", engine_said); fails++; }
  submit(0, &(ExecStream){.nops = 1, .ops = &op, .nmaps = 1, .maps = &mp, .npage_list = PAGES, .page_list = none});
  execDrain(ex);
  mem_limit_idle = NULL;
  execDestroy(ex); ex = NULL;
  memRelease(mem, io, (uint64_t)PAGES * MEM_PAGE);
  memFree(mem, pages[0], PAGES);
  memDestroy(mem);
  memLimitReport();
  printf("%s: %u of %u looks failed, %u with all work ended; %.1f million blocks read\n", fails ? "FAILED" : "ALL RIGHT", fails, looks_done, lasting, (double)blocks_read / 1e6);
  return fails != 0;
} }
int main(int argc, char **argv) { setvbuf(stdout, NULL, _IOLBF, 0); return memLimitRc(test_main(argc, argv)); }
