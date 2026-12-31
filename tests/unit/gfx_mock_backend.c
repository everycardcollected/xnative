// A link-time mock of mem, tex, shader and exec. Implements exactly the entry points gfx calls;
// anything else is left undefined so that a new dependency fails at link time instead of silently succeeding.
// Streams are deep-copied, checked against the rules implied by exec.h, ordered across queues, and partially executed
// (memory copies, fills and labels) so cross-queue ordering is observable in guest memory.
#pragma clang diagnostic ignored "-Wunused-parameter"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include "gfx_mock.h"
#include "xn_ra.h"

// errors
static uint32_t nerrors; static char error_text[256];
static void bad(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void bad(const char *fmt, ...) {
  va_list ap; va_start(ap, fmt);
  if (!nerrors++) vsnprintf(error_text, sizeof error_text, fmt, ap);
  va_end(ap);
}
uint32_t mockErrors(void) { return nerrors; }
const char *mockErrorText(void) { return error_text; }

// mem: 1 GiB of the title range, identity mapped
enum { ARENA_UNITS = 1 << 18 };     // 4 KiB units
#define ARENA_BYTES ((uint64_t)ARENA_UNITS * MEM_UNIT)
static uint64_t arena;
static uint8_t state[ARENA_UNITS];  // 0 free, 1 reserved, 2 committed
static uint8_t gpu_mapped[ARENA_UNITS / 16]; // 1 per 64 KiB page
static uint32_t rights_[ARENA_UNITS];
static uint64_t reserved_bytes, gpu_frontier;

static int arenaUp(void) {
  for (int i = 0; !arena && i < 120; i++) {
    uint64_t want = MEM_LO + ((uint64_t)i << 32);
    void *p = mmap((void *)(uintptr_t)want, ARENA_BYTES, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) continue;
    if ((uint64_t)(uintptr_t)p >= MEM_LO && (uint64_t)(uintptr_t)p + ARENA_BYTES <= MEM_HI && !((uintptr_t)p & (MEM_PAGE - 1))) arena = (uintptr_t)p;
    else munmap(p, ARENA_BYTES);
  }
#ifdef MOCK_ANY_VA   // sanitizer shadow occupies the title range: accept any address
  if (!arena) { void *p = mmap(NULL, ARENA_BYTES + MEM_PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    if (p != MAP_FAILED) arena = ((uintptr_t)p + MEM_PAGE - 1) & ~(MEM_PAGE - 1); }
#endif
  return arena != 0;
}
struct Mem { int x; };
static struct Mem the_mem;
Mem *memCreate(void *device, MemErr *why) { if (why) *why = arenaUp() ? MEM_OK : MEM_FULL; return arena ? &the_mem : NULL; }
void memDestroy(Mem *m) {}
static int span(uint64_t va, uint64_t n, uint8_t st, uint64_t *u0, uint64_t *u1) {
  if (va < arena || !n || va - arena > ARENA_BYTES || n > ARENA_BYTES - (va - arena)) return 0;
  *u0 = (va - arena) / MEM_UNIT; *u1 = (va - arena + n + MEM_UNIT - 1) / MEM_UNIT;
  for (uint64_t i = *u0; i < *u1; i++) if (state[i] != st) return 0;
  return 1;
}
MemErr memReserve(Mem *m, uint64_t va, uint64_t n, uint64_t align, uint64_t lo, uint64_t hi, uint64_t *out) {
  if (va || n % MEM_PAGE || !n || align < MEM_PAGE || align & (align - 1)) { bad("memReserve: size %llu align %llu", (unsigned long long)n, (unsigned long long)align); return MEM_ALIGN; }
  uint64_t run = 0, need = n / MEM_UNIT;
  for (uint64_t u = 0; u < ARENA_UNITS; u++) {
    if (!run && (arena + u * MEM_UNIT) % align) continue;
    run = state[u] ? 0 : run + 1;
    if (run < need) continue;
    uint64_t f = u + 1 - need;
    memset(state + f, 1, need);
    *out = arena + f * MEM_UNIT; reserved_bytes += n;
    return MEM_OK;
  }
  return MEM_FULL;
}
MemErr memRelease(Mem *m, uint64_t va, uint64_t n) {
  uint64_t a, b;
  if (!span(va, n, 1, &a, &b)) { bad("memRelease: %llx is not a reserved range", (unsigned long long)va); return MEM_NOT_RESERVED; }
  for (uint64_t p = a / 16; p < b / 16; p++) if (gpu_mapped[p]) return MEM_BUSY;
  memset(state + a, 0, b - a); reserved_bytes -= n;
  return MEM_OK;
}
MemErr memCommit(Mem *m, uint64_t va, uint64_t n, uint32_t r, int gpu) {
  uint64_t a, b;
  if (!span(va, n, 1, &a, &b)) { bad("memCommit: not reserved"); return MEM_NOT_RESERVED; }
  memset(state + a, 2, b - a); for (uint64_t i = a; i < b; i++) rights_[i] = r;
  memset((void *)(uintptr_t)va, 0, n);
  return MEM_OK;
}
MemErr memDecommit(Mem *m, uint64_t va, uint64_t n) {
  uint64_t a, b;
  if (!span(va, n, 2, &a, &b)) { bad("memDecommit: not committed"); return MEM_NOT_COMMITTED; }
  for (uint64_t p = a / 16; p < b / 16; p++) if (gpu_mapped[p]) return MEM_BUSY;
  memset(state + a, 1, b - a);
  return MEM_OK;
}
uint32_t memPageAt(Mem *m, uint64_t va) {
  if (va < arena || va >= arena + ARENA_BYTES) return MEM_NONE;
  uint64_t u = (va - arena) / MEM_UNIT;
  return state[u] == 2 ? (uint32_t)(u / 16) : MEM_NONE;
}
uint64_t memGpuFrontier(Mem *m) { return gpu_frontier; }
MemErr memProtect(Mem *m, uint64_t va, uint64_t n, uint32_t r, uint32_t *old) {
  uint64_t a, b;
  if (va % MEM_UNIT || n % MEM_UNIT) { bad("memProtect: unaligned"); return MEM_ALIGN; }
  if (!span(va, n, 2, &a, &b)) { bad("memProtect: not committed"); return MEM_NOT_COMMITTED; }
  if (old) *old = rights_[a];
  for (uint64_t i = a; i < b; i++) rights_[i] = r;
  return MEM_OK;
}
void memQuery(Mem *m, uint64_t va, MemInfo *o) {
  memset(o, 0, sizeof *o);
  if (va < arena || va >= arena + ARENA_BYTES) return;
  uint64_t u = (va - arena) / MEM_UNIT;
  o->base = arena + u * MEM_UNIT; o->bytes = MEM_UNIT; o->rights = rights_[u];
  o->state = state[u] == 2 ? MEM_COMMITTED_ : state[u] ? MEM_RESERVED_ : MEM_FREE_; o->gpu = 1;
}
static _Atomic int brackets;                          // two threads may be in there at a time (test_own_row, late-race)
void *memHostBegin(Mem *m, uint64_t va, uint64_t n, uint32_t access, uint64_t *where) {
  uint64_t a, b;
  if (!span(va, n, 2, &a, &b)) { if (where) *where = va; return NULL; }
  for (uint64_t i = a; i < b; i++) if ((rights_[i] & access) != access) { if (where) *where = arena + i * MEM_UNIT; return NULL; }
  brackets++;
  return (void *)(uintptr_t)va;
}
void memHostEnd(Mem *m, uint64_t va, uint64_t n) { if (--brackets < 0) bad("memHostEnd without begin"); }
int memHostRead(Mem *m, uint64_t va, void *dst, uint64_t n, uint64_t *where) {
  if (!n) return 1;
  void *p = memHostBegin(m, va, n, MEM_R, where);
  if (!p) return 0;
  memcpy(dst, p, (size_t)n);
  memHostEnd(m, va, n);
  return 1;
}
int memHostWrite(Mem *m, uint64_t va, const void *src, uint64_t n, uint64_t *where) {
  if (!n) return 1;
  void *p = memHostBegin(m, va, n, MEM_W, where);
  if (!p) return 0;
  memcpy(p, src, (size_t)n);
  memHostEnd(m, va, n);
  return 1;
}
const char *memText(MemErr e) { static const char *const t[] = {"ok", "align", "range", "taken", "not reserved", "not committed", "pages", "cache", "full", "busy"}; return t[e]; }
static int mapped(uint64_t va, uint64_t n) { uint64_t a, b; return span(va, n, 2, &a, &b); }

// tex
typedef struct { uint32_t dxgi; TexFormat f; } Fmt;
static const Fmt fmts[] = {   // metal raw pixel formats
  {2, {125, 123, 0, 16, 1, 1, 4, 0, 0, 1, 0}}, {10, {115, 113, 0, 8, 1, 1, 4, 0, 0, 1, 0}}, {15, {105, 103, 0, 8, 1, 1, 2, 0, 0, 1, 0}}, {16, {105, 103, 0, 8, 1, 1, 2, 0, 0, 1, 0}}, {17, {103, 103, 0, 8, 1, 1, 2, 0, 0, 1, 0}}, {18, {104, 103, 0, 8, 1, 1, 2, 0, 0, 1, 0}},
  {19, {260, 0, 0, 4, 1, 1, 1, 1, 1, 2, 0}}, {20, {260, 0, 0, 4, 1, 1, 1, 1, 1, 2, 0}}, {21, {260, 0, 0, 4, 1, 1, 1, 1, 1, 2, 0}}, {22, {260, 0, 0, 4, 1, 1, 1, 1, 1, 2, 0}},
  {24, {90, 92, 0, 4, 1, 1, 4, 0, 0, 1, 0}}, {28, {70, 73, 0, 4, 1, 1, 4, 0, 0, 1, 0}}, {29, {71, 73, 0, 4, 1, 1, 4, 0, 0, 1, 0}},
  {30, {73, 73, 0, 4, 1, 1, 4, 0, 0, 1, 0}}, {40, {252, 0, 0, 4, 1, 1, 1, 1, 0, 1, 0}}, {41, {55, 53, 0, 4, 1, 1, 1, 0, 0, 1, 0}},
  {42, {53, 53, 0, 4, 1, 1, 1, 0, 0, 1, 0}}, {61, {10, 13, 0, 1, 1, 1, 1, 0, 0, 1, 0}}, {71, {130, 0, 0, 8, 4, 4, 4, 0, 0, 1, 1}}};
TexErr texFormat(uint32_t f, TexFormat *o, char why[96]) {
  for (unsigned i = 0; i < sizeof fmts / sizeof *fmts; i++) if (fmts[i].dxgi == f) { *o = fmts[i].f; return TEX_OK; }
  if (why) snprintf(why, 96, "mock has no format %u", f);
  return TEX_REFUSED;
}
TexErr texClearWords(uint32_t f, const uint32_t v[4], uint32_t w[4], char why[96]) {
  float x[4]; memcpy(x, v, 16); memset(w, 0, 16);
  switch (f) {
    case 2: case 30: case 41: case 42: case 16: memcpy(w, v, 16); if (f == 30) { w[0] = (v[0] & 255) | (v[1] & 255) << 8 | (v[2] & 255) << 16 | v[3] << 24; w[1] = w[2] = w[3] = 0; } return TEX_OK;
    case 28: for (int i = 0; i < 4; i++) w[0] |= (uint32_t)(x[i] * 255 + .5f) << (8 * i); return TEX_OK;
  }
  if (why) snprintf(why, 96, "mock cannot pack format %u", f);
  return TEX_REFUSED;
}
TexErr texClearBits(uint32_t f, const uint32_t v[4], uint32_t w[4], char why[96]) {
  return texClearWords(f, v, w, why);
}
// Only the game recorder asks for mip ranges, and it is off here: no range.
TexErr texSub(const TexDesc *d, const TexLayout *l, uint32_t plane, uint32_t sub, TexSub *out) {
  (void)d; (void)l; (void)plane; (void)sub; (void)out;
  return TEX_E_DESC;
}
TexErr texLayout(const TexDesc *d, TexLayout *o, char why[96]) {
  TexFormat f;
  memset(o, 0, sizeof *o);
  if (texFormat(d->format, &f, why) != TEX_OK) return TEX_REFUSED;
  if ((d->mode != 0 && d->mode != 24 && d->mode != 27 && d->mode != TEX_MODE_NONE) || d->dimension < 1 || d->dimension > 3 || !d->levels || !d->slices || !d->samples) { bad("texLayout: bad desc"); return TEX_E_DESC; }
  for (uint32_t l = 0; l < d->levels; l++) {
    uint64_t w = d->width >> l ? d->width >> l : 1, h = d->height >> l ? d->height >> l : 1, z = d->depth >> l ? d->depth >> l : 1;
    o->bytes += ((w + f.block_w - 1) / f.block_w * f.bytes + 255) / 256 * 256 * ((h + f.block_h - 1) / f.block_h) * z * d->slices * d->samples;
  }
  o->bytes = (o->bytes + MEM_PAGE - 1) & ~(MEM_PAGE - 1);
  o->align = MEM_PAGE; o->nsub = d->levels * d->slices; o->plane_count = f.planes; o->block_bytes = f.bytes; o->mode = d->mode == 27 ? 27 : 0;
  return TEX_OK;
}
int mock_pieces;
enum { NTEX = 256 };
typedef struct { int live, dirty; uint64_t va; uint32_t h, s; int joined, linear; } TexRec;
int mock_tex_way;          // how the next texture gets its id. 0: texAdd. 1: texJoin, with the picture mock_join_h of another. 2: as a shared linear one
uint32_t mock_join_h;
struct Tex { TexRec t[NTEX]; void (*gone)(void *, uint32_t, uint32_t, uint64_t); void *ctx; int unhanded; uint64_t wrote; };
static struct Tex the_tex;
Tex *texCreate(Mem *m) { return &the_tex; }
void texDestroy(Tex *t) {}
TexErr texAdd(Tex *t, const TexDesc *d, uint64_t va, uint32_t h, uint32_t s, int w, TexId *out) {
  TexLayout l;
  if (texLayout(d, &l, NULL) != TEX_OK || !mapped(va, l.bytes) || va % l.align || !h) { bad("texAdd: bad texture at %llx", (unsigned long long)va); return TEX_E_DESC; }
  for (uint32_t i = 0; i < NTEX; i++) if (!t->t[i].live) { t->t[i] = (TexRec){1, 1, va, h, s, 0, 0}; *out = i; return TEX_OK; }
  return TEX_E_FULL;
}
TexErr texAddOrJoin(Tex *t, const TexDesc *d, uint64_t va, uint32_t *h, uint32_t *s, int w, TexId *out) {
  return texAdd(t, d, va, h ? *h : 0, s ? *s : 0, w, out);
}
// Never ready in the mock: every texture has its own storage, there is no linear plan.
TexErr texAddOrJoinEx(Tex *t, const TexDesc *d, uint64_t va, uint32_t *h, uint32_t *s, int w, uint32_t flags, TexId *out) {
  const TexErr r = texAddOrJoin(t, d, va, h, s, w, out);
  if (r == TEX_OK) t->t[*out].linear = (flags & TEX_ADD_SHARED_LINEAR) != 0;
  return r;
}
int texIsSharedLinear(Tex *t, TexId i) { return mock_tex_way == 2 && i < NTEX && t->t[i].linear; }   // else nobody treats it as one
int texLinearPlan(const TexDesc *d, uint64_t va, uint32_t *metal_out, uint64_t *pitch, uint64_t *bytes, uint32_t *reason) {
  (void)d; (void)va;
  if (mock_tex_way == 2) { *metal_out = 70; *pitch = 256; *bytes = 65536; return 1; }   // RGBA8Unorm
  (void)pitch; (void)bytes; if (reason) *reason = 1; return 0;
}
int texSharedLinearReady(Tex *t) { (void)t; return 0; }
int texGpuWroteDoneSl(Tex *t, TexId i, uint64_t epoch, int failed) { (void)t; (void)i; (void)epoch; (void)failed; return 0; }
uint32_t texSlNoteFailed(Tex *t, uint64_t lo) { (void)t; (void)lo; return 0; }
void texRemove(Tex *t, TexId i, uint64_t after) {
  if (i >= NTEX || !t->t[i].live) { bad("texRemove: dead id"); return; }
  t->t[i].live = 0;
  if (t->gone && !t->t[i].joined) t->gone(t->ctx, t->t[i].h, t->t[i].s, after);
}
TexErr texJoin(Tex *t, const TexDesc *d, uint64_t va, int wr, TexId *out, uint32_t *h, uint32_t *st) {
  if (mock_tex_way == 1) for (uint32_t i = 0; i < NTEX; i++) if (!t->t[i].live) { t->t[i] = (TexRec){1, 1, va, mock_join_h, 0, 1, 0}; *out = i; *h = mock_join_h; *st = 0; return TEX_OK; }
  (void)t; (void)d; (void)va; (void)wr; *out = 0; if (h) *h = 0; if (st) *st = 0;
  return TEX_E_DESC;
}
void texRetire(Tex *t, uint64_t va, uint64_t bytes) {}
void texInvalidateRawRange(Tex *t, uint64_t va, uint64_t bytes) { (void)t; (void)va; (void)bytes; }
uint32_t mock_raw_told, mock_raw_later;   // of the last write by address told: the levels of the texture mock_raw_tex that its list draws behind it
TexId mock_raw_tex;
void texRawWrote(Tex *t, const TexRawWrite *w, int held) {
  (void)t; (void)held;
  mock_raw_told++; mock_raw_later = 0;
  for (uint32_t i = 0; i < w->nlater; i++) if (w->later[i].tex == mock_raw_tex) mock_raw_later |= w->later[i].area.levels ? w->later[i].area.levels : ~0u;
}
int texSurfaceNewer(Tex *t, uint64_t va, uint64_t bytes) { (void)t; (void)va; (void)bytes; return 0; }
uint64_t mock_raw_up_lo, mock_raw_up_hi;   // a surface lies here
void (*mock_raw_up_queued)(void);
uint32_t texRawUploads(Tex *t, uint64_t va, uint64_t bytes, int how, const struct XnCohWrote *drawn, uint32_t ndrawn, GpuConvertJob *out, uint32_t max) {
  (void)t; (void)how; (void)drawn; (void)ndrawn;
  if (va >= mock_raw_up_hi || va + bytes <= mock_raw_up_lo) return 0;
  if (out && max) *out = (GpuConvertJob){.va = va, .bytes = (uint32_t)bytes};
  return 1;
}
uint32_t texExportGpuRawRange(Tex *t, uint64_t va, uint64_t bytes, GpuConvertJob *out, uint32_t max) {
  (void)t; (void)va; (void)bytes; (void)out; (void)max; return 0;
}
uint32_t texSnapshotGpuRawRange(Tex *t, uint64_t va, uint64_t bytes, struct XnCohRawCommitItem *out, uint32_t max) {
  (void)t; (void)va; (void)bytes; (void)out; (void)max; return 0;
}
void texCommitGpuRawItems(Tex *t, const struct XnCohRawCommitItem *items, uint32_t nitems) {
  (void)t; (void)items; (void)nitems;
}
void texCommitGpuRawRange(Tex *t, uint64_t va, uint64_t bytes) { (void)t; (void)va; (void)bytes; }
void texRecordGpuRawExportJobs(Tex *t, uint64_t count, uint64_t bytes) { (void)t; (void)count; (void)bytes; }
int texHasMappedCpu(Tex *t, TexId id) { (void)t; (void)id; return 0; }
uint32_t texJobsRange(Tex *t, TexId id, uint64_t lo_va, uint64_t hi_va, int to_title, GpuConvertJob *out, uint32_t max) {
  (void)t; (void)id; (void)lo_va; (void)hi_va; (void)to_title; (void)out; (void)max; return 0;
}
uint32_t texJobsRangeArea(Tex *t, TexId id, const struct XnCohArea *a, uint64_t lo_va, uint64_t hi_va, int to_title, GpuConvertJob *out, uint32_t max) {
  (void)a; return texJobsRange(t, id, lo_va, hi_va, to_title, out, max);
}
void texSetGone(Tex *t, void (*g)(void *, uint32_t, uint32_t, uint64_t), void *ctx) { t->gone = g; t->ctx = ctx; }
uint32_t texSync(Tex *t, GpuConvertJob *j, uint32_t max) {
  uint32_t n = 0;
  if (t->unhanded) bad("texSync before texHanded");
  for (uint32_t i = 0; i < NTEX && n < max; i++) if (t->t[i].live && t->t[i].dirty) {
    t->t[i].dirty = 0; memset(&j[n], 0, sizeof j[n]); j[n].texture = t->t[i].h; j[n].va = t->t[i].va; j[n].bytes = 4; n++; }
  t->unhanded = 1;
  return n;
}
void texHanded(Tex *t) { if (!t->unhanded) bad("texHanded without texSync"); t->unhanded = 0; }
uint32_t texEnded(Tex *t, uint64_t ticket, GpuConvertJob *j, uint32_t max) { return 0; }
uint32_t texEndedEmit(Tex *t, uint64_t ticket, void (*emit)(void *, const ExecConvert *, uint32_t), void *ctx) {
  (void)t; (void)ticket; (void)emit; (void)ctx; return 0;
}
MockWrote mock_wrote[64]; uint32_t mock_nwrote;   // the last marks, in order
void texGpuWroteArea(Tex *t, TexId i, const struct XnCohArea *a, uint8_t tag, uint64_t stamp) {
  (void)stamp;
  mock_wrote[mock_nwrote++ % 64] = (MockWrote){i, a ? a->levels : 0, a ? a->slice : 0, a ? a->slices : 0};
  (void)tag;
  if (i >= NTEX || !t->t[i].live) bad("texGpuWrote: dead id");
  t->wrote++;
}
int texGpuWroteEnded(Tex *t, TexId i, const struct XnCohArea *a, uint8_t tag, uint64_t stamp, uint64_t ticket) { (void)ticket; texGpuWroteArea(t, i, a, tag, stamp); return 1; }
void texUndrawnFrame(Tex *t, uint64_t frame, struct XnCohUndrawn *out) { (void)t; (void)frame; (void)out; }
// Conversion coalescing off in the mock.
void texSetConvCoalesce(Tex *t, uint32_t f) { (void)t; (void)f; }
void texConvNote(Tex *t, TexConvSrc src, const GpuConvertJob *jobs, uint32_t n) { (void)t; (void)src; (void)jobs; (void)n; }
void texSetWaitTicket(Tex *t, void (*wait_ticket)(void *ctx, uint64_t ticket), void *ctx) { (void)t; (void)wait_ticket; (void)ctx; }
void texSetExplicitWrite(Tex *t, int enable) { (void)t; (void)enable; }
uint32_t execDrainUavDirty(Exec *e, uint32_t *rows, uint32_t max) { (void)e; (void)rows; (void)max; return 0; }
void texActivate(Tex *t, TexId i) { if (i >= NTEX || !t->t[i].live) bad("texActivate: dead id"); }
uint64_t mockGpuWrote(void) { return the_tex.wrote; }
uint32_t mockLiveTextures(void) { uint32_t n = 0; for (int i = 0; i < NTEX; i++) n += the_tex.t[i].live != 0; return n; }

// shader
ShaderErr shaderCompile(const uint8_t *g, size_t n, const ShaderCompileOpts *opt, ShaderOutput *o) {
  MockShader h;
  memset(o, 0, sizeof *o);
  if (n < sizeof h) { snprintf(o->why, sizeof o->why, "short container"); return SHADER_BAD_INPUT; }
  memcpy(&h, g, sizeof h);
  if (h.magic != MOCK_SHADER_MAGIC || h.static_samplers > 8 || n < sizeof h + 16ull * h.static_samplers) { snprintf(o->why, sizeof o->why, "bad container"); return SHADER_BAD_INPUT; }
  if (h.refuse) { snprintf(o->why, sizeof o->why, "unsupported opcode"); return SHADER_REFUSED; }
  if (!(opt->flags & SHADER_OPT_ENGINE_ABI) || !(opt->flags & SHADER_OPT_FAULT_TRAP)) bad("shaderCompile: options");
  o->reflect.stage = (ShaderStage)h.stage; o->reflect.simd_width = 32; memcpy(o->reflect.group, h.group, 12);
  o->reflect.user_words = h.user_words; o->reflect.static_sampler_count = h.static_samplers;
  memcpy(o->reflect.static_samplers, g + sizeof h, 16ull * h.static_samplers);
  o->ir_len = 64; o->ir_bytes = calloc(1, 64); snprintf((char *)o->ir_bytes, 64, "mock ir stage %u words %u base %u", h.stage, h.user_words, opt->static_sampler_base);
  return SHADER_OK;
}
void shaderFree(ShaderOutput *o) { free(o->ir_bytes); o->ir_bytes = NULL; }

// exec
enum { NHANDLE = 4096, NSTREAM = 4096, NEVENT = 8192, NQ = 16, NITEM = 4096, NFENCE = 256 };
typedef enum { H_FREE, H_TEX, H_VIEW, H_PIPE } HKind;
typedef struct { HKind kind; int dead; uint64_t release; ExecTextureDesc t; ExecHandle parent; uint32_t level, slice; ExecPipelineDesc p; } Handle;
typedef struct Note { struct Note *next; uint64_t v; void (*fn)(void *); void (*fn_ex)(void *, int); void *ctx; } Note;
struct ExecFence { uint64_t *cell; Note *notes; int live; };
typedef struct { int kind; uint64_t ticket, value, mask, va; uint32_t bytes; ExecCmp cmp; ExecFence *f; } Item;
typedef struct { ExecStream s, *live; int done; uint32_t queue; } Rec;
typedef struct { MockViewRow v; uint64_t release; uint32_t last_gen; uint32_t pending_freed_gen; } RowRec;
struct Exec {
  ExecConfig c;
  Handle h[NHANDLE]; Rec s[NSTREAM]; uint64_t tickets, qsub[NQ];
  Item q[NQ][NITEM]; uint32_t head[NQ], tail[NQ]; int hold[NQ];
  struct ExecFence f[NFENCE];
  RowRec *rows; uint32_t (*samps)[4]; uint8_t *samp_set;
  ExecRowFreedFn row_freed_fn; void *row_freed_ctx;
  MockEvent ev[NEVENT]; uint32_t nev;
  uint64_t converts; int fail, pumping, again;
};
static Exec *E;

Exec *execCreate(void *device, Mem *m, const ExecConfig *c, ExecErr *why) {
  if (E || !c->queues || c->queues > NQ || c->view_rows < 2 || c->sampler_rows < 2) { if (why) *why = EXEC_E_DESC; return NULL; }
  E = calloc(1, sizeof *E); E->c = *c;
  E->rows = calloc(c->view_rows, sizeof *E->rows); E->samps = calloc(c->sampler_rows, 16); E->samp_set = calloc(c->sampler_rows, 1);
  if (why) *why = EXEC_OK;
  return E;
}
static void freeStream(ExecStream *s) {
  free((void *)(uintptr_t)s->ops); free((void *)(uintptr_t)s->passes); free((void *)(uintptr_t)s->draws); free((void *)(uintptr_t)s->dispatches);
  free((void *)(uintptr_t)s->copies); free((void *)(uintptr_t)s->clears); free((void *)(uintptr_t)s->rects); free((void *)(uintptr_t)s->barriers); free((void *)(uintptr_t)s->bar_ranges);
  free((void *)(uintptr_t)s->labels); free((void *)(uintptr_t)s->maps); free((void *)(uintptr_t)s->page_list);
  free((void *)(uintptr_t)s->rasters); free((void *)(uintptr_t)s->binds); free((void *)(uintptr_t)s->upload);
}
void execDestroy(Exec *e) {
  for (uint64_t i = 1; i <= e->tickets; i++) freeStream(&e->s[i].s);
  for (int i = 0; i < NHANDLE; i++) { free((void *)(uintptr_t)e->h[i].p.geometry_lib); free((void *)(uintptr_t)e->h[i].p.pixel_lib); free((void *)(uintptr_t)e->h[i].p.compute_lib); }
  free(e->rows); free(e->samps); free(e->samp_set); free(e);
  E = NULL;
}
void mockReset(void) { nerrors = 0; error_text[0] = 0; memset(&the_tex, 0, sizeof the_tex); memset(gpu_mapped, 0, sizeof gpu_mapped); gpu_frontier = 0; brackets = 0; }
ExecCounts execCount(Exec *e) { return (ExecCounts){.tickets = e ? e->tickets : 0}; }
static void event(MockEventKind k, uint32_t q, uint64_t t, uint64_t v, ExecFence *f) { if (E->nev < NEVENT) E->ev[E->nev++] = (MockEvent){k, q, t, v, f}; else bad("event log full"); }

static Handle *H(ExecHandle h) { return h && h < NHANDLE && E->h[h].kind != H_FREE && !E->h[h].dead ? &E->h[h] : NULL; }
static Handle *T(ExecHandle h) { Handle *p = H(h); return p && p->kind != H_PIPE ? p : NULL; }
static ExecHandle newHandle(HKind k) {
  for (uint32_t i = 1; i < NHANDLE; i++) if (E->h[i].kind == H_FREE) { E->h[i].kind = k; return i; }
  bad("handle table full");
  return 0;
}
static int allDone(uint64_t upto) { for (uint64_t i = 1; i <= upto; i++) if (!E->s[i].done) return 0; return 1; }
static void sweep(void) {
  for (int i = 1; i < NHANDLE; i++) if (E->h[i].kind != H_FREE && E->h[i].dead && allDone(E->h[i].release)) {
    Handle *h = &E->h[i];
    free((void *)(uintptr_t)h->p.geometry_lib); free((void *)(uintptr_t)h->p.pixel_lib); free((void *)(uintptr_t)h->p.compute_lib);
    memset(h, 0, sizeof *h);
  }
  for (uint32_t r = 1; r < E->c.view_rows; r++) {
    if (!E->rows[r].v.live && E->rows[r].pending_freed_gen && allDone(E->rows[r].release)) {
      uint32_t g = E->rows[r].pending_freed_gen;
      E->rows[r].pending_freed_gen = 0;
      if (E->row_freed_fn) E->row_freed_fn(E->row_freed_ctx, r, g);
    }
  }
}
static void drop(ExecHandle h, uint64_t after) {
  Handle *p = H(h);
  if (!p) { bad("release of dead handle %u", h); return; }
  p->dead = 1; p->release = after;
  sweep();
}
void execRelease(Exec *e, ExecHandle h, uint64_t after) { drop(h, after); }
void execReleaseAfterQueued(Exec *e, ExecHandle h) { drop(h, e->tickets); }
ExecHandle execTexture(Exec *e, const ExecTextureDesc *d) {
  if (!d->format || !d->width || !d->height || !d->depth || !d->levels || !d->slices || !d->samples || d->type > 8 || !(d->usage & 1)) { bad("execTexture: bad desc"); return 0; }
  ExecHandle h = newHandle(H_TEX); if (h) { e->h[h].t = *d; }
  return h;
}
ExecHandle execTextureLazy(Exec *e, const ExecTextureDesc *d) { return execTexture(e, d); }
// Shared heaps: this device has none.
int execPlacesStart(Exec *e) { (void)e; return 0; }
void execTexturePlace(ExecHandle h) { (void)h; }
uint32_t execTextureHeld(ExecHandle h) { (void)h; return UINT32_MAX; }
ExecHandle execTextureLazyByLevel(Exec *e, const ExecTextureDesc *d) { (void)e; (void)d; return 0; }
void execSetLeftOut(Exec *e, void (*fn)(void *, const ExecConvert *), void *ctx) { (void)e; (void)fn; (void)ctx; }
void execLevelsDue(Exec *e, uint32_t (*fn)(void *, uint32_t), void *ctx);
void execTextureId(ExecHandle h, uint32_t id);
void execConvertExpect(const ExecConvert *j, uint32_t n);
void execLevelsDue(Exec *e, uint32_t (*fn)(void *, uint32_t), void *ctx) { (void)e; (void)fn; (void)ctx; }
void execTextureId(ExecHandle h, uint32_t id) { (void)h; (void)id; }
void execConvertExpect(const ExecConvert *j, uint32_t n) { (void)j; (void)n; }
uint32_t g_xn_levels_check;
void execTextureTellPlace(Exec *e, ExecHandle h);
void execTextureTellPlace(Exec *e, ExecHandle h) { (void)e; (void)h; }
void execTextureFirst(Exec *e, ExecHandle h, uint32_t first, int raise) { (void)e; (void)h; (void)first; (void)raise; }
void execPlacesLook(Exec *e) { (void)e; }
int execStorageRelease(Exec *e, ExecHandle h) { (void)e; (void)h; return 0; }
ExecHandle execTexturePlaced(Exec *e, const ExecTextureDesc *d, uint64_t va, uint64_t guest_bytes, uint32_t d3d_flags) {
  (void)va; (void)guest_bytes; (void)d3d_flags;
  return execTexture(e, d);
}
int execTextureIsLazy(ExecHandle h) { (void)h; return 0; }
ExecHandle execTextureViewTyped(Exec *e, ExecHandle of, uint32_t f, uint32_t type, uint32_t l, uint32_t nl, uint32_t s, uint32_t ns) {
  ExecHandle h = execTextureView(e, of, f, l, nl, s, ns);
  if (h && type != ~0u) e->h[h].t.type = type;
  return h;
}
ExecHandle execTextureView(Exec *e, ExecHandle of, uint32_t f, uint32_t l, uint32_t nl, uint32_t s, uint32_t ns) {
  Handle *p = T(of);
  if (!p || p->kind != H_TEX) { bad("execTextureView of bad handle %u", of); return 0; }
  if (!f || !nl || !ns || l + nl > p->t.levels || s + ns > p->t.slices) { bad("execTextureView: range"); return 0; }
  ExecHandle h = newHandle(H_VIEW);
  if (h) { Handle *v = &e->h[h]; v->t = e->h[of].t; v->t.format = f; v->parent = of; v->level = l; v->slice = s; v->t.levels = nl; v->t.slices = ns; }
  return h;
}
#include "../../src/exec/exec_dev.h"
static void *dup_(const void *p, size_t n) { if (!n) return NULL; void *q = malloc(n); memcpy(q, p, n); return q; }
__attribute__((weak)) int execHasPackedShader(Exec *e, uint64_t guest_hash) { (void)e; (void)guest_hash; return 0; }
__attribute__((weak)) void execWireShader(Exec *e, const void *lib, size_t bytes, uint64_t plan) { (void)e; (void)lib; (void)bytes; (void)plan; }
__attribute__((weak)) int execRoadLater(ExecHandle h, void (*run)(void *), void *arg) { (void)h; (void)run; (void)arg; return 0; }
__attribute__((weak)) int execRoadForm(Exec *e, ExecHandle h, const void *lib, size_t bytes, const uint32_t group[3], uint32_t simd, char why[160]) { (void)e; (void)h; (void)lib; (void)bytes; (void)group; (void)simd; (void)why; return 0; }
int execPackHasMasked(Exec *e, uint64_t guest_hash) { (void)e; (void)guest_hash; return 0; }   // no shader pack here
int execPipelineSecondForm(Exec *e, ExecHandle h, uint64_t guest, const void *lib, size_t bytes, const uint32_t group[3], uint32_t simd, char why[160]) {
  (void)e; (void)h; (void)guest; (void)lib; (void)bytes; (void)group; (void)simd; snprintf(why, 160, "the mock has none"); return 0;
}
ExecHandle execPipelineEx(Exec *e, const ExecPipelineDesc *d, ExecPipeOutcome *out_outcome, char why[160]) {
  if (out_outcome) *out_outcome = EXEC_PIPE_OUTCOME_FAIL;
  int cs = d->compute_bytes != 0, gs = d->geometry_bytes != 0, zero = 1;
  for (int i = 0; i < 32; i++) zero &= !d->key[i];
  const char *w = cs == gs ? "need exactly one of compute and geometry" : cs && d->pixel_bytes ? "compute with pixel" : zero ? "no key" : !d->simd ? "no simd"
    : (cs || d->mesh) && !(d->group[0] && d->group[1] && d->group[2]) ? "no group size" : d->targets > 8 ? "targets" : gs && !d->samples ? "samples" : d->strip_cut > 2 ? "strip cut" : NULL;
  for (uint32_t i = 0; !w && i < 8; i++) if ((i >= d->targets && d->format[i]) || d->write_mask[i] > 15 || d->blend[i][1] > 18 || d->blend[i][3] > 4) w = "target state";
  if (!w && (d->depth[2] > 7 || (d->depth[3] && (!d->depth_format || d->stencil_front[3] > 7)))) w = "depth state";
  if (w) { snprintf(why, 160, "%s", w); bad("execPipeline: %s", w); return 0; }
  ExecHandle h = newHandle(H_PIPE);
  if (h) {
    Handle *p = &e->h[h]; p->p = *d; p->p.geometry_lib = dup_(d->geometry_lib, d->geometry_bytes); p->p.pixel_lib = dup_(d->pixel_lib, d->pixel_bytes); p->p.compute_lib = dup_(d->compute_lib, d->compute_bytes);
    if (out_outcome) *out_outcome = EXEC_PIPE_OUTCOME_COMPILED;
  }
  return h;
}
ExecHandle execPipeline(Exec *e, const ExecPipelineDesc *d, char why[160]) {
  return execPipelineEx(e, d, NULL, why);
}
int execViewRow(Exec *e, uint32_t row, uint32_t gen, ExecHandle r, ExecHandle w, uint32_t w1, uint32_t w3) {
  if (!row || row >= e->c.view_rows) { bad("execViewRow: row %u", row); return 0; }
  RowRec *x = &e->rows[row];
  if (x->v.live) bad("execViewRow: row %u overwritten without release", row);
  if (!allDone(x->release)) bad("execViewRow: row %u reused while queued work may read it", row);
  if (!gen || gen == x->last_gen) bad("execViewRow: row %u generation %u not bumped", row, gen);
  if ((!r && !w) || (r && !T(r)) || (w && !T(w))) bad("execViewRow: row %u handles %u/%u", row, r, w);
  if (w && T(w) && !(T(w)->t.usage & 2)) bad("execViewRow: storage view without write usage");
  x->v = (MockViewRow){.row = {.read = r, .write = w, .word1 = w1, .word3 = w3, .levels = r && T(r) ? T(r)->t.levels : 1, .generation = gen}, .read = r, .write = w, .live = 1};
  x->last_gen = gen;
  return 1;
}
void execSetRowFreed(Exec *e, ExecRowFreedFn fn, void *ctx) { if (e) { e->row_freed_fn = fn; e->row_freed_ctx = ctx; } }
void execRowRelease(Exec *e, uint32_t row, uint64_t after) {
  if (!row || row >= e->c.view_rows || !e->rows[row].v.live) { bad("execRowRelease: row %u is not live", row); return; }
  e->rows[row].v.live = 0; e->rows[row].release = after;
}
void execRowReleaseAfterQueuedGen(Exec *e, uint32_t row, uint32_t gen) {
  execRowRelease(e, row, e->tickets);
  if (row && row < e->c.view_rows) {
    e->rows[row].pending_freed_gen = gen;
    if (gen && allDone(e->rows[row].release)) {
      e->rows[row].pending_freed_gen = 0;
      if (e->row_freed_fn) e->row_freed_fn(e->row_freed_ctx, row, gen);
    }
  }
}
void execRowReleaseAfterQueued(Exec *e, uint32_t row) { execRowReleaseAfterQueuedGen(e, row, 0); }
int execRowFree(Exec *e, uint32_t row) { return row && row < e->c.view_rows && !e->rows[row].v.live && allDone(e->rows[row].release); }
ExecErr execSamplerRow(Exec *e, uint32_t row, const uint32_t w[4], char why[96]) {
  if (!row || row >= e->c.sampler_rows) { bad("execSamplerRow: row %u", row); snprintf(why, 96, "row"); return EXEC_E_DESC; }
  if ((w[2] >> 26 & 3) == 3 || (w[1] & 0xfff) > (w[1] >> 12 & 0xfff)) { snprintf(why, 96, "mip filter or lod range"); return EXEC_E_DESC; }
  memcpy(e->samps[row], w, 16); e->samp_set[row] = 1;
  return EXEC_OK;
}

// stream checks (every rule exec.h's field types imply)
typedef struct { ExecRefusal *l; uint32_t max, n, op; } Ck;
static void no(Ck *c, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void no(Ck *c, const char *fmt, ...) {
  if (c->n < c->max) { va_list ap; va_start(ap, fmt); c->l[c->n].op = c->op; vsnprintf(c->l[c->n].what, sizeof c->l[c->n].what, fmt, ap); va_end(ap); }
  c->n++;
}
static int finite(float f) { return f - f == 0; }
static void ckStage(Ck *c, const ExecStream *s, const ExecStageData *d, const char *n) {
  if (d->user_at & 15) no(c, "%s user_at %u is not 16-byte aligned", n, d->user_at);
  if ((uint64_t)d->user_at + d->user_words * 4ull > s->upload_bytes) no(c, "%s user data outside upload", n);
}
static void ckArgs(Ck *c, uint64_t va, uint32_t stride, uint32_t max, uint32_t need) {
  if (!va || va & 3 || stride & 3 || stride < need || !max) no(c, "indirect args va %llx stride %u max %u", (unsigned long long)va, stride, max);
  else if (!mapped(va, (uint64_t)stride * (max - 1) + need)) no(c, "indirect args unmapped");
}
static void ckTarget(Ck *c, const ExecTarget *t, const ExecPass *p, int depth, const char *n) {
  if (!t->texture) { if (t->load || t->read_only) no(c, "%s: load action without texture", n); return; }
  Handle *h = T(t->texture);
  if (!h) { no(c, "%s: dead texture %u", n, t->texture); return; }
  if (!(h->t.usage & 4)) no(c, "%s: texture has no render target usage", n);
  uint32_t total = h->t.type == 7 ? h->t.depth >> t->level : h->t.slices;
  if (t->level >= h->t.levels || t->slice + p->layers > (total ? total : 1)) no(c, "%s: level %u slice %u", n, t->level, t->slice);
  if (t->load > EXEC_DISCARD || t->discard_after > 1 || t->read_only > 1 || t->pad) no(c, "%s: enums", n);
  if (t->read_only && (t->load != EXEC_LOAD || !depth)) no(c, "%s: read-only with clear", n);
  uint32_t w = h->t.width >> (h->level + t->level), hh = h->t.height >> (h->level + t->level);
  if (p->width > (w ? w : 1) || p->height > (hh ? hh : 1)) no(c, "%s: pass larger than target", n);
  for (int i = 0; i < 4; i++) if (t->load == EXEC_CLEAR && !finite(t->clear[i])) no(c, "%s: clear value", n);
}
static void ckCopySide(Ck *c, ExecHandle t, uint32_t level, uint32_t slice, const uint32_t o[3], const uint32_t sz[3], const char *n) {
  Handle *h = T(t);
  if (!h) { no(c, "copy %s: dead texture", n); return; }
  if (level >= h->t.levels || slice >= h->t.slices) { no(c, "copy %s: level/slice", n); return; }
  for (int i = 0; i < 3; i++) {
    uint32_t d = (i == 0 ? h->t.width : i == 1 ? h->t.height : h->t.depth) >> level; if (!d) d = 1; if (i < 2) d = (d + 3) & ~3u;
    if (!sz[i] || o[i] > d || sz[i] > d - o[i]) no(c, "copy %s: axis %d %u+%u of %u", n, i, o[i], sz[i], d);
  }
}
// A record that is only looked at (EXEC_BARRIER_LOOK_ONLY) has no op: the next barrier from `at` on that needs one.
static uint32_t ckPastLooks(const ExecStream *s, uint32_t at) {
  while (at < s->nbarriers && (s->barriers[at].after & EXEC_BARRIER_LOOK_ONLY)) at++;
  return at;
}
uint32_t execCheckWith(Exec *e, const ExecStream *s, ExecRefusal *list, uint32_t max) {
  Ck k = {list, max, 0, 0}, *c = &k;
  if (s->version != EXEC_VERSION) { no(c, "version %u", s->version); return c->n; }
  if (s->flags & ~3u) no(c, "flags");
#define ARR(cnt_, p) if (s->cnt_ && !s->p) { no(c, #p " is null"); return c->n; }
  ARR(nops, ops) ARR(npasses, passes) ARR(ndraws, draws) ARR(ndispatches, dispatches) ARR(ncopies, copies) ARR(nclears, clears) ARR(nrects, rects)
  ARR(nbarriers, barriers) ARR(nbar_ranges, bar_ranges) ARR(nlabels, labels) ARR(nresolves, resolves) ARR(nmaps, maps) ARR(npage_list, page_list) ARR(nrasters, rasters) ARR(nbinds, binds) ARR(upload_bytes, upload)
  for (uint32_t i = 0; i < s->nbinds; i++) {
    const ExecBind *b = &s->binds[i];
    ckStage(c, s, &b->geometry, "geometry"); ckStage(c, s, &b->pixel, "pixel"); ckStage(c, s, &b->compute, "compute");
    if (!b->nviews != !b->view_heap || (b->nviews && !mapped(b->view_heap, b->nviews * 32ull))) no(c, "bind %u view heap", i);
    if (!b->nsamplers != !b->sampler_heap || (b->nsamplers && !mapped(b->sampler_heap, b->nsamplers * 16ull))) no(c, "bind %u sampler heap", i);
  }
  for (uint32_t i = 0; i < s->nrasters; i++) {
    const ExecRaster *r = &s->rasters[i];
    for (int j = 0; j < 6; j++) if (!finite(r->viewport[j])) no(c, "raster %u viewport", i);
    if (r->viewport[2] < 0 || r->viewport[3] < 0 || r->cull > 2 || r->front_ccw > 1 || r->depth_clip > 1 || ((r->topology < 1 || r->topology > 5) && r->topology != 17)) no(c, "raster %u state", i);
    if (!r->shading_rate[0] || !r->shading_rate[1]) no(c, "raster %u shading rate", i);
  }
  uint32_t used[9] = {0}, next_draw = 0;
  if (mock_pieces) for (uint32_t i = s->nops; i-- > 0;) if (s->ops[i].op < 9) used[s->ops[i].op] = s->ops[i].at;   // a piece starts in the middle, and goes on in order
  for (uint32_t i = 0; i < s->nops; i++) {
    uint32_t at = s->ops[i].at; c->op = i;
    const uint32_t lim[9] = {s->npasses, s->ndispatches, s->ncopies, s->nclears, s->nbarriers, s->nlabels, s->nresolves, s->nmaps, s->npage_list};
    if (s->ops[i].op == EXEC_OP_QUERY_ZERO) continue;
    if (s->ops[i].op > EXEC_OP_LIST || at >= lim[s->ops[i].op]) { no(c, "op %u index %u", s->ops[i].op, at); continue; }
    if (s->ops[i].op == EXEC_OP_BARRIER) used[EXEC_OP_BARRIER] = ckPastLooks(s, used[EXEC_OP_BARRIER]);
    if (at != used[s->ops[i].op]++) no(c, "op %u entry %u is out of order or reused", s->ops[i].op, at);
    switch (s->ops[i].op) {
      case EXEC_OP_PASS: {
        const ExecPass *p = &s->passes[at]; uint32_t any = 0;
        if (!p->width || !p->height || !p->layers) no(c, "pass has no area");
        if (p->first_draw != next_draw || p->draws > s->ndraws - p->first_draw) { no(c, "pass draws %u+%u", p->first_draw, p->draws); break; }
        next_draw += p->draws;
        for (int j = 0; j < 8; j++) { char n[16]; snprintf(n, sizeof n, "color %d", j); ckTarget(c, &p->color[j], p, 0, n); any |= p->color[j].load == EXEC_CLEAR; }
        ckTarget(c, &p->depth, p, 1, "depth"); ckTarget(c, &p->stencil, p, 1, "stencil"); any |= p->depth.load == EXEC_CLEAR || p->stencil.load == EXEC_CLEAR;
        if (!p->draws && !any) no(c, "pass does nothing");
        for (uint32_t j = p->first_draw; j < p->first_draw + p->draws; j++) {
          const ExecDraw *d = &s->draws[j]; Handle *h = H(d->pipeline);
          if (!h || h->kind != H_PIPE || h->p.compute_bytes) { no(c, "draw %u pipeline", j); continue; }
          if (d->flags & ~31u || d->raster >= s->nrasters || d->bind >= s->nbinds) { no(c, "draw %u indices", j); continue; }
          if (!(d->flags & EXEC_DRAW_MESH) != !h->p.mesh) no(c, "draw %u mesh flag disagrees with pipeline", j);
          if ((d->flags & EXEC_DRAW_MESH) && (d->flags & EXEC_DRAW_INDEXED)) no(c, "draw %u mesh and indexed", j);
          if ((d->flags & EXEC_DRAW_INDEX32) && !(d->flags & EXEC_DRAW_INDEXED)) no(c, "draw %u index32 without indexed", j);
          if (d->flags & EXEC_DRAW_INDEXED) { if (!d->index_va || !d->index_bytes || !mapped(d->index_va, d->index_bytes)) no(c, "draw %u index buffer", j); }
          else if (d->index_va || d->index_bytes) no(c, "draw %u stray index buffer", j);
          if (d->flags & EXEC_DRAW_INDIRECT) {
            ckArgs(c, d->args_va, d->args_stride, d->args_max, d->flags & EXEC_DRAW_INDEXED ? 20 : d->flags & EXEC_DRAW_MESH ? 12 : 16);
            if (d->count_va && !mapped(d->count_va, 4)) no(c, "draw %u count buffer", j);
          } else {
            if (d->args_va || d->count_va || d->args_max) no(c, "draw %u stray indirect args", j);
            if (!d->count[0] || !d->instances || ((d->flags & EXEC_DRAW_MESH) && (!d->count[1] || !d->count[2]))) no(c, "draw %u is empty", j);
          }
          for (uint32_t t = 0; t < 8; t++) { Handle *x = T(p->color[t].texture); if ((x ? x->t.format : 0) != (t < h->p.targets ? h->p.format[t] : 0)) no(c, "draw %u target %u format", j, t); }
          Handle *dh = T(p->depth.texture);
          if ((dh ? dh->t.format : 0) != h->p.depth_format) no(c, "draw %u depth format", j);
          if (dh && p->depth.read_only && h->p.depth[1]) no(c, "draw %u writes read-only depth", j);
        }
        break; }
      case EXEC_OP_DISPATCH: {
        const ExecDispatch *d = &s->dispatches[at]; Handle *h = H(d->pipeline);
        if (!h || h->kind != H_PIPE || !h->p.compute_bytes) no(c, "dispatch pipeline");
        if (d->flags & ~(uint32_t)(EXEC_DRAW_INDIRECT | EXEC_DRAW_THREADS) || d->bind >= s->nbinds) no(c, "dispatch fields");
        if (d->flags & EXEC_DRAW_INDIRECT) ckArgs(c, d->args_va, d->args_stride, d->args_max, 12);
        else if (!d->count[0] || !d->count[1] || !d->count[2] || d->args_va) no(c, "dispatch counts");
        break; }
      case EXEC_OP_COPY: {
        const ExecCopy *y = &s->copies[at];
        int ft = y->kind == EXEC_COPY_FROM_TEXTURE || y->kind == EXEC_COPY_TEXTURE, tt = y->kind == EXEC_COPY_TO_TEXTURE || y->kind == EXEC_COPY_TEXTURE;
        if (y->kind > EXEC_COPY_FILL) { no(c, "copy kind"); break; }
        if (!ft != !y->from_texture || !tt != !y->to_texture) no(c, "copy textures do not match kind");
        if (ft) ckCopySide(c, y->from_texture, y->from_level, y->from_slice, y->from_origin, y->size, "source");
        else if (y->kind != EXEC_COPY_FILL && (!y->bytes || !mapped(y->from_va, y->bytes))) no(c, "copy source memory");
        if (tt) ckCopySide(c, y->to_texture, y->to_level, y->to_slice, y->to_origin, y->size, "dest");
        else if (!y->bytes || !mapped(y->to_va, y->bytes)) no(c, "copy dest memory");
        if (ft != tt && !y->row_bytes) no(c, "copy has no row pitch");
        if (y->plane > 2) no(c, "copy plane");
        if (ft && T(y->from_texture) && T(y->from_texture)->t.format == 260 && y->plane != 1 && y->plane != 2) no(c, "copy D32S8 plane");
        if (tt && T(y->to_texture) && T(y->to_texture)->t.format == 260 && y->plane != 1 && y->plane != 2) no(c, "copy D32S8 plane");
        break; }
      case EXEC_OP_CLEAR: {
        const ExecClear *y = &s->clears[at];
        if (!y->texture == !y->to_va) { no(c, "clear needs exactly one of texture and memory"); break; }
        if (y->texture) {
          Handle *h = T(y->texture);
          if (!h || y->level >= h->t.levels || y->slice >= (h->t.type == 7 ? h->t.depth : h->t.slices)) { no(c, "clear texture"); break; }
          if (y->plane > 2 || (h->t.format == 260 && y->plane != 1 && y->plane != 2)) no(c, "clear plane");
          if (y->first_rect + (uint64_t)y->rects > s->nrects) { no(c, "clear rects"); break; }
          for (uint32_t j = 0; j < y->rects; j++) { ExecRect r = s->rects[y->first_rect + j]; if (r.left < 0 || r.top < 0 || r.right <= r.left || r.bottom <= r.top) no(c, "clear rect %u", j); }
        } else if (!y->bytes || y->bytes & 3 || !mapped(y->to_va, y->bytes) || y->rects) no(c, "clear memory");
        break; }
      case EXEC_OP_BARRIER: { const ExecBarrier *b = &s->barriers[at]; if (!(b->after & EXEC_STAGE_ALL) || !b->before || (b->after & ~(uint32_t)(EXEC_STAGE_ALL | EXEC_BARRIER_FLAGS)) || (b->before & ~(uint32_t)EXEC_STAGE_ALL)) no(c, "barrier stages"); if (b->range_n && (b->range_off > s->nbar_ranges || b->range_n > s->nbar_ranges - b->range_off)) no(c, "barrier ranges"); break; }
      case EXEC_OP_LABEL: { const ExecLabel *l = &s->labels[at]; if ((l->bytes != 4 && l->bytes != 8) || l->va % l->bytes || !mapped(l->va, l->bytes) || l->clock > 1) no(c, "label"); break; }
      case EXEC_OP_MAP: {
        const ExecMap *m = &s->maps[at];
        if (!m->pages || m->first_page > s->npage_list || m->pages > s->npage_list - m->first_page || (m->va & (MEM_PAGE - 1)) || !mapped(m->va, (uint64_t)m->pages * MEM_PAGE))
          no(c, "map");
        break; }
      default: no(c, "op %u is never emitted by gfx", s->ops[i].op);
    }
  }
  if (mock_pieces) return c->n;
  if (next_draw != s->ndraws || used[0] != s->npasses || used[1] != s->ndispatches || used[2] != s->ncopies || used[3] != s->nclears ||
      ckPastLooks(s, used[4]) != s->nbarriers || used[5] != s->nlabels || used[7] != s->nmaps) no(c, "unreferenced entries");
  return c->n;
}

// queues
static int same(const ExecStream *a, const ExecStream *b) {
#define EQ(n, p) (a->n == b->n && (!a->n || !memcmp(a->p, b->p, a->n * sizeof *a->p)))
  return EQ(nops, ops) && EQ(npasses, passes) && EQ(ndraws, draws) && EQ(ndispatches, dispatches) && EQ(ncopies, copies) && EQ(nclears, clears) && EQ(nrects, rects) &&
         EQ(nbarriers, barriers) && EQ(nbar_ranges, bar_ranges) && EQ(nlabels, labels) && EQ(nmaps, maps) && EQ(npage_list, page_list) && EQ(nrasters, rasters) && EQ(nbinds, binds) && EQ(upload_bytes, upload);
}
static void run(uint64_t t) {
  Rec *r = &E->s[t];
  if (!same(&r->s, r->live)) bad("stream %llu changed between submit and execution", (unsigned long long)t);
  for (uint32_t i = 0; i < r->s.nops; i++) {
    ExecOp o = r->s.ops[i];
    if (o.op == EXEC_OP_COPY) {
      const ExecCopy *c = &r->s.copies[o.at];
      if (c->kind == EXEC_COPY_MEMORY) memcpy((void *)(uintptr_t)c->to_va, (void *)(uintptr_t)c->from_va, c->bytes);
    } else if (o.op == EXEC_OP_CLEAR) {
      const ExecClear *c = &r->s.clears[o.at];
      for (uint64_t k = 0; !c->texture && k + 4 <= c->bytes; k += 4) memcpy((void *)(uintptr_t)(c->to_va + k), &c->words[k / 4 & 3], 4);
    } else if (o.op == EXEC_OP_LABEL) { const ExecLabel *l = &r->s.labels[o.at]; memcpy((void *)(uintptr_t)l->va, &l->value, l->bytes); }
    else if (o.op == EXEC_OP_MAP) {
      const ExecMap *m = &r->s.maps[o.at];
      uint64_t g = (m->va - arena) / MEM_PAGE;
      for (uint32_t k = 0; k < m->pages; k++) gpu_mapped[g + k] = r->s.page_list[m->first_page + k] != MEM_NONE;
    }
  }
}
static void fire(ExecFence *f) {
  for (Note **p = &f->notes; *p;) {
    Note *n = *p;
    if (*f->cell < n->v) { p = &n->next; continue; }
    *p = n->next;
    if (n->fn_ex) n->fn_ex(n->ctx, 0);
    else if (n->fn) n->fn(n->ctx);
    free(n);
  }
}
static int ready(const Item *i) {
  if (i->kind == MOCK_WAIT) return *i->f->cell >= i->value;
  if (i->kind != MOCK_LABEL_WAIT) return 1;
  uint64_t v = 0; memcpy(&v, (void *)(uintptr_t)i->va, i->bytes); v &= i->mask;
  return i->cmp == EXEC_CMP_GE ? v >= i->value : i->cmp == EXEC_CMP_EQ ? v == i->value : i->cmp == EXEC_CMP_NE ? v != i->value : v > i->value;
}
static void pump(void) {
  if (E->pumping) { E->again = 1; return; }
  E->pumping = 1;
  do {
    E->again = 0;
    for (uint32_t q = 0; q < E->c.queues; q++) while (!E->hold[q] && E->head[q] != E->tail[q]) {
      Item i = E->q[q][E->head[q] % NITEM];
      if (!ready(&i)) break;
      E->head[q]++; E->again = 1;
      if (i.kind == MOCK_SUBMIT) {
        run(i.ticket); event(MOCK_DONE_SUBMIT, q, i.ticket, 0, NULL);
        Rec *r = &E->s[i.ticket]; ExecStream *live = r->live;
        r->done = 1;
        while (gpu_frontier < E->tickets && E->s[gpu_frontier + 1].done) gpu_frontier++;
        if (E->c.ended) E->c.ended(E->c.ctx, i.ticket, 0);
        if (live->done) live->done(live, live->ctx); // `live` is gfx memory: dead after this
        r->live = NULL;
        sweep();
      } else if (i.kind == MOCK_SIGNAL) { __atomic_store_n(i.f->cell, i.value, __ATOMIC_RELEASE); event(MOCK_DONE_SIGNAL, q, 0, i.value, i.f); fire(i.f); }
      else event(i.kind == MOCK_WAIT ? MOCK_DONE_WAIT : MOCK_DONE_LABEL_WAIT, q, 0, i.value, i.f);
    }
  } while (E->again);
  E->pumping = 0;
}
static void enqueue(uint32_t q, Item i) {
  if (q >= E->c.queues) { bad("queue %u", q); return; }
  if (E->tail[q] - E->head[q] >= NITEM) { bad("queue full"); return; }
  event((MockEventKind)i.kind, q, i.ticket, i.value, i.f);
  E->q[q][E->tail[q]++ % NITEM] = i;
  pump();
}
int execMapSync(Exec *e, const ExecMap *maps, uint32_t nmaps, const uint32_t *pages, uint32_t npages) {
  if (!e || !nmaps || !npages) return 1;
  ExecOp *ops = calloc(nmaps, sizeof(ExecOp));
  uint32_t *copy = malloc((size_t)npages * sizeof(uint32_t));
  if (!ops || !copy) { free(ops); free(copy); return 0; }
  for (uint32_t i = 0; i < nmaps; i++) ops[i] = (ExecOp){EXEC_OP_MAP, i};
  if (pages) memcpy(copy, pages, (size_t)npages * sizeof(uint32_t));
  else for (uint32_t i = 0; i < npages; i++) copy[i] = MEM_NONE;
  ExecStream s = {.version = EXEC_VERSION, .nops = nmaps, .ops = ops, .nmaps = nmaps, .maps = maps, .npage_list = npages, .page_list = copy};
  uint64_t sub = execSubmit(e, 0, &s);
  free(ops); free(copy);
  return sub != 0;
}
int execMapAsync(Exec *e, const ExecMap *maps, uint32_t nmaps, const uint32_t *pages, uint32_t npages, void (*done)(void *), void *ctx) {
  int ok = execMapSync(e, maps, nmaps, pages, npages);
  if (ok && done) done(ctx);
  return ok;
}
int execMapAsyncEx(Exec *e, const ExecMap *maps, uint32_t nmaps, const uint32_t *pages, uint32_t npages, ExecMapAsyncExFn done, void *ctx) {
  int ok = execMapSync(e, maps, nmaps, pages, npages);
  if (ok && done) done(ctx, 1, e ? e->tickets : 1u);
  return ok;
}
// Never armed here (execMapsLiveNarrowOn == 0), so execMapAsyncVaFree is reached only from an explicit test; it maps as execMapAsyncEx does.
int execMapsLiveNarrowOn(Exec *e) { (void)e; return 0; }
int execMapAsyncVaFree(Exec *e, const ExecMap *maps, uint32_t nmaps, uint32_t npages, int proven, ExecMapAsyncExFn done, void *ctx) {
  (void)proven;
  return execMapAsyncEx(e, maps, nmaps, NULL, npages, done, ctx);
}
void execSetVaProgress(Exec *e, ExecVaProgressFn fn, void *ctx) { (void)e; (void)fn; (void)ctx; }
int execVaInUse(Exec *e, uint64_t va, uint64_t bytes) { (void)e; (void)va; (void)bytes; return 0; }
void execSetQueueType(Exec *e, uint32_t queue, ExecQueueType type) { (void)e; (void)queue; (void)type; }
uint64_t execSubmit(Exec *e, uint32_t q, ExecStream *s) {
  ExecRefusal r;
  if (e->fail) return 0;
  if (execCheckWith(e, s, &r, 1)) { bad("execSubmit: op %u %s", r.op, r.what); return 0; }
  if (e->tickets + 1 >= NSTREAM) { bad("stream log full"); return 0; }
  Rec *x = &e->s[++e->tickets];
  x->s = *s; x->live = s; x->queue = q;
#define DUP(n, p) x->s.p = dup_(s->p, s->n * sizeof *s->p);
  DUP(nops, ops) DUP(npasses, passes) DUP(ndraws, draws) DUP(ndispatches, dispatches) DUP(ncopies, copies) DUP(nclears, clears) DUP(nrects, rects)
  DUP(nbarriers, barriers) DUP(nbar_ranges, bar_ranges) DUP(nlabels, labels) DUP(nmaps, maps) DUP(npage_list, page_list) DUP(nrasters, rasters) DUP(nbinds, binds) DUP(upload_bytes, upload)
  uint64_t t = e->tickets;
  uint64_t sub = q < NQ ? ++e->qsub[q] : 0;
  enqueue(q, (Item){.kind = MOCK_SUBMIT, .ticket = t});
  return sub;
}
void execBatchBegin(Exec *e) { (void)e; }
void execBatchEnd(Exec *e) { (void)e; }
void execConvert(Exec *e, const GpuConvertJob *j, uint32_t n) {
  for (uint32_t i = 0; i < n; i++) if (!T(j[i].texture) || j[i].kernel >= TEX_KERNELS) bad("execConvert: job %u", i);
  e->converts += n;
}
void execConvertAsync(Exec *e, const GpuConvertJob *j, uint32_t n, ExecConvertCommitFn on_commit, void *ctx) {
  execConvert(e, j, n);
  if (on_commit) on_commit(ctx, e->tickets + 1);
}
void execConvertAsyncOnQueue(Exec *e, uint32_t q, const GpuConvertJob *j, uint32_t n, ExecConvertCommitFn on_commit, void *ctx) {
  (void)q;
  if (mock_raw_up_queued && n && mock_raw_up_hi && !j[0].to_title) { mock_raw_up_queued(); return; }
  execConvertAsync(e, j, n, on_commit, ctx);
}
void execConvertMaintUpload(Exec *e, const GpuConvertJob *j, uint32_t n) {
  execConvert(e, j, n);
}
void execConvertMaintUploadGpuEnded(Exec *e, const GpuConvertJob *j, uint32_t n) {
  execConvert(e, j, n);
}
void execConvertMaintRevive(Exec *e, const GpuConvertJob *j, uint32_t n) {
  execConvert(e, j, n);
}
int execBoostMaintUploadForTex(Exec *e, ExecHandle h) {
  (void)e; (void)h;
  return 0;
}
int mock_upload_pending, mock_upload_waits;
int execTexUploadNeedsWait(Exec *e, ExecHandle h) {
  (void)e;
  return h && mock_upload_pending;
}
int execWaitTexPublication(Exec *e, ExecHandle h) {
  mock_upload_waits++;
  (void)e; (void)h;
  return 0;
}
void execConvertAsyncMaintBackground(Exec *e, const GpuConvertJob *j, uint32_t n, ExecConvertCommitFn on_commit, void *ctx) {
  execConvertAsync(e, j, n, on_commit, ctx);
}
uint64_t execArrivalEpoch(Exec *e) { (void)e; return 0; }
uint64_t execTicketArrivalHi(Exec *e, uint64_t t) { (void)e; (void)t; return 0; }
uint64_t execTicketArrivalLo(Exec *e, uint64_t t) { (void)e; (void)t; return 0; }
uint32_t execSharedLinUsage(uint32_t metal_format) { (void)metal_format; return mock_tex_way == 2 ? ~0u : 0; }
ExecHandle execTextureShared(Exec *e, const ExecTextureDesc *d, uint64_t va, uint64_t pitch, uint64_t bytes, uint32_t *rej) {
  if (mock_tex_way == 2) return execTexture(e, d);
  (void)e; (void)d; (void)va; (void)pitch; (void)bytes; if (rej) *rej = 1; return 0;
}
int execTextureIsShared(ExecHandle h) { (void)h; return 0; }
uint64_t execDrainStampCommitted(Exec *e) { (void)e; return 0; }
uint32_t execDrainUavDirtyTicket(Exec *e, uint64_t t, uint32_t *rows, uint32_t max, int *noslot) {
  (void)e; (void)t; (void)rows; (void)max; if (noslot) *noslot = 1; return 0;
}
void execRbSlotNote(Exec *e, int noslot, int global_extra) { (void)e; (void)noslot; (void)global_extra; }
uint64_t execWaitAllCommitted(Exec *e) { (void)e; return 0; }
uint32_t execPsoHeavyQueued(void) { return 0; }
uint32_t memGpuRangeRbAlias(Mem *m, uint64_t va, uint64_t bytes) { (void)m; (void)va; (void)bytes; return MEM_RB_UNBACKED; }
uint64_t execConvertMaintOwned(Exec *e, const GpuConvertJob *j, uint32_t n) {
  if (!n) return 0;
  execConvert(e, j, n);
  return (uint64_t)e->converts;
}
void execWaitTicket(Exec *e, uint64_t ticket) { (void)e; (void)ticket; }
ExecFence *execFence(Exec *e, uint64_t *cell) {
  for (int i = 0; i < NFENCE; i++) if (!e->f[i].live) { e->f[i] = (struct ExecFence){cell, NULL, 1}; return &e->f[i]; }
  bad("fence table full");
  return NULL;
}
void execSignal(Exec *e, uint32_t q, ExecFence *f, uint64_t v) { enqueue(q, (Item){.kind = MOCK_SIGNAL, .f = f, .value = v}); }
int execSignalMaint(Exec *e, ExecFence *f, uint64_t v) { if (!e || !f) return 0; execFenceSet(f, v); return 1; }
int execSignalMaintOwned(Exec *e, ExecFence *f, uint64_t v, uint64_t own_lo, uint64_t own_hi) { (void)own_lo; (void)own_hi; return execSignalMaint(e, f, v); }
void execWait(Exec *e, uint32_t q, ExecFence *f, uint64_t v) { enqueue(q, (Item){.kind = MOCK_WAIT, .f = f, .value = v}); }
void execWaitLabelPred(Exec *e, uint32_t q, uint64_t va, uint32_t n, uint64_t mask, ExecCmp c, uint64_t v) {
  if (!mapped(va, n)) { bad("label wait on unmapped memory"); return; }
  enqueue(q, (Item){.kind = MOCK_LABEL_WAIT, .va = va, .bytes = n, .mask = mask, .cmp = c, .value = v});
}
void execWaitLabel(Exec *e, uint32_t q, uint64_t va, uint32_t n, uint64_t v) { execWaitLabelPred(e, q, va, n, ~0ull, EXEC_CMP_GE, v); }
void execFenceNotify(ExecFence *f, uint64_t v, void (*fn)(void *), void *ctx) {
  Note *n = malloc(sizeof *n); *n = (Note){f->notes, v, fn, NULL, ctx}; f->notes = n;
  pump(); fire(f);
}
int execFenceNotifyEx(ExecFence *f, uint64_t v, void (*fn)(void *, int), void *ctx) {
  if (__atomic_load_n(f->cell, __ATOMIC_ACQUIRE) >= v) { fn(ctx, 0); return 1; }
  Note *n = malloc(sizeof *n); *n = (Note){f->notes, v, NULL, fn, ctx}; f->notes = n;
  pump(); fire(f);
  return 0;
}
int execFenceFailed(const ExecFence *f, uint64_t v) { (void)f; (void)v; return 0; }
int execFenceHasFailure(const ExecFence *f) { (void)f; return 0; }
void execFenceSet(ExecFence *f, uint64_t v) { __atomic_store_n(f->cell, v, __ATOMIC_RELEASE); fire(f); pump(); }
void execDrain(Exec *e) { memset(e->hold, 0, sizeof e->hold); pump(); }
int execWaitIdleNoFault(Exec *e, uint64_t timeout_ns) { (void)timeout_ns; execDrain(e); return 1; }
int execQueueDrainWaits(Exec *e, uint32_t q, uint64_t timeout_ns, int *waited) { (void)e; (void)q; (void)timeout_ns; if (waited) *waited = 0; return 1; }
void execPoke(Exec *e) { (void)e; pump(); }
void execCacheFlush(Exec *e) { (void)e; }
int execCacheCounters(Exec *e, uint64_t out[7]) { (void)e; (void)out; return 0; }
int execTextureMaterialize(Exec *e, ExecHandle h) { (void)e; (void)h; return 1; }
uint32_t execTextureUsage(ExecHandle h) {
  Handle *o = T(h);
  return o ? o->t.usage : 0u;
}
int g_mock_atomic64 = 0;
int execSupportsAtomic64(Exec *e) { (void)e; return g_mock_atomic64; }
uint32_t execTextureFormat(ExecHandle h) {
  Handle *o = T(h);
  if (o && o->parent) {
    Handle *p = T(o->parent);
    if (p) return p->t.format;
  }
  return o ? o->t.format : 0u;
}
uint64_t mock_stage_shown;   // since when the row last asked for is in a shader-visible slot
int execStageViewRowForUpload(Exec *e, ExecHandle upload, uint32_t new_row, uint32_t new_gen, uint32_t old_row, uint32_t old_gen, uint64_t shown) {
  mock_stage_shown = shown;
  (void)e; (void)upload; (void)new_row; (void)new_gen; (void)old_row; (void)old_gen;
  return 0;
}
int execStageOwnHelps(void) { return 1; }
void execStageOwnWrites(Exec *e, int on) { (void)e; (void)on; }
void execTextureGameWrites(Exec *e, ExecHandle h) { (void)e; (void)h; }
void execLevelsStats(Exec *e, ExecLevelsStats *out) { (void)e; memset(out, 0, sizeof *out); }
int execRowChanging(Exec *e, uint32_t row, uint32_t gen) { (void)e; (void)row; (void)gen; return 0; }
int execRowSettled(Exec *e, uint32_t row, uint32_t gen) { (void)e; (void)row; (void)gen; return 1; }
int execRowLate(Exec *e, uint32_t row, uint32_t gen) { (void)e; (void)row; (void)gen; return 0; }
int execRowLateBlack(Exec *e, uint32_t row, uint32_t gen, uint32_t old_row, uint32_t old_gen, int how) { (void)e; (void)row; (void)gen; (void)old_row; (void)old_gen; (void)how; return 0; }
void execRowLateNote(Exec *e, uint32_t row, uint32_t gen, uint32_t old_row, uint32_t old_gen, uint64_t slot) { (void)e; (void)row; (void)gen; (void)old_row; (void)old_gen; (void)slot; }
uint32_t execStageWhy(void) { return 0; }
uint32_t mock_early_for_tex;
void execPromoteDsEarlyForTex(Exec *e, ExecHandle h) { (void)e; (void)h; mock_early_for_tex++; }
uint64_t execDsEarlyForTex(Exec *e) { (void)e; return mock_early_for_tex; }
int execTextureEnsureUsage(Exec *e, ExecHandle h, uint32_t add_usage) {
  Handle *o = T(h);
  if (!e || !o) return 0;
  o->t.usage |= add_usage;
  for (int i = 1; i < NHANDLE; i++) {
    if (e->h[i].kind == H_VIEW && !e->h[i].dead && e->h[i].parent == h) e->h[i].t.usage |= add_usage;
  }
  return 1;
}
static uint32_t g_mock_sync_one_calls;
static uint32_t g_mock_revive_calls;
static uint32_t g_mock_sync_one_last_mip_mask;
static TexReviveCause g_mock_sync_one_last_cause;
static TexId g_mock_sync_one_ids[32];
static uint32_t g_mock_sync_one_nids;
static uint64_t g_mock_sync_one_ticket_snap[32];
void mockTexSyncOneReset(void) {
  g_mock_sync_one_calls = 0;
  g_mock_revive_calls = 0;
  g_mock_sync_one_last_mip_mask = 0;
  g_mock_sync_one_last_cause = TEX_REVIVE_OTHER;
  g_mock_sync_one_nids = 0;
}
uint32_t mockTexSyncOneCalls(void) { return g_mock_sync_one_calls; }
uint32_t mockTexReviveCalls(void) { return g_mock_revive_calls; }
uint32_t mockTexSyncOneLastMipMask(void) { return g_mock_sync_one_last_mip_mask; }
TexReviveCause mockTexSyncOneLastCause(void) { return g_mock_sync_one_last_cause; }
int mockTexSyncOneSawBeforeTicket(TexId id, uint64_t ticket) {
  for (uint32_t i = 0; i < g_mock_sync_one_nids; i++)
    if (g_mock_sync_one_ids[i] == id && g_mock_sync_one_ticket_snap[i] < ticket) return 1;
  return 0;
}
void texRevive(Tex *t, TexId id) { (void)t; (void)id; g_mock_revive_calls++; }
uint32_t texSyncOneMipsCause(Tex *t, TexId id, uint32_t mip_mask, TexReviveCause cause,
                             void (*emit)(void *, const GpuConvertJob *, uint32_t), void *ctx) {
  (void)t; (void)emit; (void)ctx;
  g_mock_sync_one_calls++;
  g_mock_sync_one_last_mip_mask = mip_mask;
  g_mock_sync_one_last_cause = cause;
  if (g_mock_sync_one_nids < 32u) {
    g_mock_sync_one_ids[g_mock_sync_one_nids] = id;
    g_mock_sync_one_ticket_snap[g_mock_sync_one_nids] = mockLastTicket();
    g_mock_sync_one_nids++;
  }
  return 0;
}
void *texRa(Tex *t) { (void)t; return NULL; }
int execReadTexture(Exec *e, ExecHandle h, uint32_t l, uint32_t s, const uint32_t r[6], void *o, size_t n) { (void)e; (void)h; (void)l; (void)s; (void)r; (void)o; (void)n; return 0; }
uint32_t memGpuPageAt(Mem *m, uint64_t va) { (void)m; (void)va; return MEM_NONE; }
const void *memPageBytes(Mem *m, uint32_t p) { (void)m; (void)p; return NULL; }
const void *memPagePin(Mem *m, uint32_t p) { (void)m; (void)p; return NULL; }
#include "mem_pin_mock.h"
void memPageUnpin(Mem *m, uint32_t p) { (void)m; (void)p; }
void execTripwires(Exec *e, ExecTripwires *out) { (void)e; if (out) memset(out, 0, sizeof *out); }
int execIsDead(Exec *e) { return e ? e->fail : 0; }
int execHasFailure(Exec *e) { return e ? e->fail : 1; }
uint64_t execCommitted(Exec *e) { return e ? e->tickets : 0; }
uint64_t execEnded(Exec *e) { return e ? gpu_frontier : 0; }
uint64_t execEndedOk(Exec *e) { return (e && !e->fail) ? gpu_frontier : 0; }
void execFault(Exec *e, const char *name, const char *fmt, ...) {
  (void)name; (void)fmt;
  if (e) e->fail = 1;
}
void execFaultCountOnly(Exec *e, const char *name) {
  (void)name;
  if (e) e->fail = 1;
}
void execFaultEmitOnly(Exec *e, const char *name, const char *fmt, ...) {
  (void)e; (void)name; (void)fmt;
}
void execQueueFailProducer(Exec *e, uint32_t queue) { (void)e; (void)queue; }
void execQueueFailProducerLabels(Exec *e, uint32_t queue, const ExecLabel *labels, uint32_t nlabels) { (void)e; (void)queue; (void)labels; (void)nlabels; }
void execQueueReset(Exec *e, uint32_t queue) { (void)e; (void)queue; }
int texProbeVa(Tex *t, uint64_t va, TexProbeInfo *out) { (void)t; (void)va; if (out) memset(out, 0, sizeof *out); return 0; }

// inspection
void mockHold(Exec *e, uint32_t q, int on) { e->hold[q] = on; if (!on) pump(); }
uint32_t mockEvents(const MockEvent **o) { *o = E->ev; return E->nev; }
const ExecStream *mockStream(uint64_t t) { return t && t <= E->tickets ? &E->s[t].s : NULL; }
const ExecStream *mockLive(uint64_t t) { return t && t <= E->tickets ? E->s[t].live : NULL; }
uint64_t mockLastTicket(void) { return E->tickets; }
MockViewRow mockView(uint32_t r) { return r < E->c.view_rows ? E->rows[r].v : (MockViewRow){.live = 0}; }
int mockSampler(uint32_t r, uint32_t w[4]) { if (r >= E->c.sampler_rows || !E->samp_set[r]) return 0; memcpy(w, E->samps[r], 16); return 1; }
const ExecPipelineDesc *mockPipeline(ExecHandle h) { Handle *p = H(h); return p && p->kind == H_PIPE ? &p->p : NULL; }
const ExecTextureDesc *mockTexture(ExecHandle h) { Handle *p = T(h); return p ? &p->t : NULL; }
int mockImageResolves(const uint32_t w[8]) {   // written from the gfx.h layout comment, not from gfx_desc.c
  if (w[0] != XN_DESC_IMAGE_W0 || w[7] != XN_DESC_IMAGE_W7 || w[6] != (w[4] ^ 0xffffffffu) || w[4] >= E->c.view_rows) return 0;
  RowRec *r = &E->rows[w[4]];
  return r->v.live && r->v.row.generation == w[5];
}
uint32_t mockLiveHandles(void) { uint32_t n = 0; sweep(); for (int i = 1; i < NHANDLE; i++) n += E->h[i].kind != H_FREE; return n; }
uint32_t mockLiveRows(void) { uint32_t n = 0; for (uint32_t i = 1; i < E->c.view_rows; i++) n += E->rows[i].v.live != 0; return n; }
uint32_t mockPending(void) { uint32_t n = 0; for (uint32_t q = 0; q < E->c.queues; q++) n += E->tail[q] - E->head[q]; return n; }
uint64_t mockReservedBytes(void) { return reserved_bytes; }
uint64_t mockConverts(void) { return E->converts; }
void mockFailSubmit(int on) { E->fail = on; }
void execInvalidateRt(Exec *e, uint64_t va, uint64_t bytes) { (void)e; (void)va; (void)bytes; }
void execSetNativeBindHooks(Exec *e, ExecNbFallbackFn fb_fn, ExecNbSpecReqFn spec_fn, void *ud) { (void)e; (void)fb_fn; (void)spec_fn; (void)ud; }
void execInstallSpecializedPipe(Exec *e, ExecHandle base_pipe, ExecHandle spec_pipe, const void *proof_pair) { (void)e; (void)base_pipe; (void)spec_pipe; (void)proof_pair; }
void execInstallFallbackPipe(Exec *e, ExecHandle base_pipe, ExecHandle fallback_pipe) { (void)e; (void)base_pipe; (void)fallback_pipe; }
unsigned execPackClassSpecKeepMask(Exec *e, ExecHandle base, int is_compute) { (void)e; (void)base; (void)is_compute; return 0u; }
// Gfx reads a pipeline's pack stages / key32 for precompile counts and [PSO_STRICT_WAIT]; the mock has no objects.
ExecObject *execObject(ExecHandle h) { (void)h; return NULL; }
ShaderErr shaderCompileBound(const uint8_t *guest_bytes, size_t guest_len, const ShaderCompileOpts *opts, const void *variant_proof, ShaderOutput *out) {
  (void)variant_proof;
  return shaderCompile(guest_bytes, guest_len, opts, out);
}
void gpuc2VariantProofDigest(const void *p, const void *vp, uint8_t out_sha256[32]) {
  (void)p; (void)vp;
  if (out_sha256) memset(out_sha256, 0, 32);
}
int execQueueWaits(Exec *e, uint32_t q) { (void)e; (void)q; return 0; }   // nothing here ever waits
void execQueryResults(uint64_t *written, uint64_t *lost) { *written = *lost = 0; }   // no visibility counts here
uint32_t execTextureShows(ExecHandle h, uint32_t level) { (void)h; (void)level; return 2; }
void execLeftBoundAdd(Exec *e, const ExecConvert *j, uint64_t va, uint64_t bytes) { (void)e; (void)j; (void)va; (void)bytes; }
int execGoneMadeByEdit(const Exec *e) { (void)e; return 0; }

// AS_CHECK (src/exec/exec_as_check.inc) is off here: gfx_queue.c only names these.
uint32_t g_xn_as_check;
void execAsHomeNote(const XnAsHomeJob *j, uint32_t n) { (void)j; (void)n; }
// gfx_pso.c asks these two of the parts these tests leave out. Weak: a test that links the real ones keeps them.
__attribute__((weak)) uint32_t execNbLearnInto(const char *path) { (void)path; return 0u; }
__attribute__((weak)) int shaderReadsFormats(const uint8_t *code, size_t len) { (void)code; (void)len; return 0; }
__attribute__((weak)) int gpuc2Corners(void) { return 0; }   // XNATIVE_CORNERS stays off
__attribute__((weak)) int shaderReadsCorners(const uint8_t *code, size_t len) { (void)code; (void)len; return 0; }
