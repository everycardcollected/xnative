// CPU test of src/gfx/xn_tm_game.c on the real owner (libxnative_ra.a) with stand-ins for guest memory, the old engine and the
// executor: the new texture memory overwrites guest memory only where the old engine does, and shows no older bytes than it.
//
// Every stand-in writes a letter into `said`, in the order things are queued or done:
// R the bytes whose newest version is in a surface come home: the old engine writes them back and waits for that
// X a write-back of a surface that nobody waits for, on the MAINT queue U a conversion memory -> texture
// S a piece of a command list W the write-back of a copy, on the list's queue I the old engine is told of a write by address
//
// test_tm_safe [case] exit 1 = a case failed. tests/unit/tm_safe_mutants.py plants the faults.
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "exec_dev.h"
#include "exec_upload.h"
#include "gfx_internal.h"
#include "xn_prof.h"
#include "xn_tm_again.h"
#include "xn_tm_free.h"
#include "xn_tm_game.h"
#include "xn_tm_guard.h"
#include "xn_tm_tex.h"

#define VA 0x1080000000ull
enum { PAGES = 64, PART = 16384, PAGE = 65536, FIRST = 10 };
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static char said[256]; static uint32_t nsaid;
static uint8_t in_surface[PAGES * 4];      // the old engine's `Gpu`: the newest bytes of the part are in a surface
static uint8_t memory[PAGES * 4];         // who wrote the part of guest memory last: 0, DRAWN or COPIED
enum { DRAWN = 1, COPIED = 2 };
static int refuse_handles, unreadable, busy;  // no texture handles left; the game may not read the page; the claim cannot be dropped
static int refuse_reads, slow_reads, reads_open, visitors;
static uint64_t arrivals = 1;
static uint32_t brought, converted;        // parts, jobs
static void say(char c) { pthread_mutex_lock(&mu); if (nsaid < sizeof said - 1) { said[nsaid++] = c; said[nsaid] = 0; } pthread_mutex_unlock(&mu); }
static void hush(void) { pthread_mutex_lock(&mu); nsaid = 0; said[0] = 0; brought = converted = 0; pthread_mutex_unlock(&mu); }
static uint32_t newer(uint64_t va, uint64_t n, int take) {
  uint32_t k = 0;
  pthread_mutex_lock(&mu);
  for (uint64_t p = (va - VA) / PART; p <= (va + n - 1 - VA) / PART && p < PAGES * 4; p++) { k += in_surface[p]; if (take && in_surface[p]) { in_surface[p] = 0; if (take == 1) memory[p] = DRAWN; } }
  pthread_mutex_unlock(&mu);
  return k;
}

// stand-ins: guest memory
static uint32_t gone[PAGES], moved[PAGES];   // no page; or another one than at the start
uint32_t xnTmGuardPageAt(Mem *m, uint64_t va) { (void)m;
  if (va >= VA && va < VA + PAGES * (uint64_t)PAGE) { const uint32_t p = (uint32_t)((va - VA) / PAGE); if (gone[p] || moved[p]) return gone[p] ? XN_TM_NO_PAGE : moved[p]; }
  return va >= VA && va < VA + PAGES * (uint64_t)PAGE ? FIRST + (uint32_t)((va - VA) / PAGE) : XN_TM_NO_PAGE; }
void xnTmGuardProtect(Mem *m, const XnTmArm *a, uint32_t n) { (void)m; (void)a; (void)n; }
void xnTmGuardOn(Mem *m, XnTm *t) { (void)m; (void)t; }
void xnTmGuardOff(Mem *m) { (void)m; }
// the old engine
uint32_t texRawUploads(Tex *t, uint64_t va, uint64_t bytes, int how, const struct XnCohWrote *drawn, uint32_t ndrawn, GpuConvertJob *out, uint32_t max) { (void)t; (void)va; (void)bytes; (void)how; (void)drawn; (void)ndrawn; (void)out; (void)max; return 0; }
uint32_t texExportGpuRawRange(Tex *t, uint64_t va, uint64_t n, GpuConvertJob *out, uint32_t max) {
  (void)t;
  const uint32_t k = newer(va, n, 0) != 0;
  if (k && out && max) out[0] = (GpuConvertJob){.va = va, .bytes = (uint32_t)n, .texture = 99, .to_title = 1};
  return k;
}
int texSurfaceNewer(Tex *t, uint64_t va, uint64_t n) { (void)t; return newer(va, n, 0) != 0; }
uint32_t texHomeView(Tex *t, uint64_t va, uint64_t n, void *ctx, TexHomeQueue q, TexHomeNote note, TexHomeVisit v, TexHomeCheck *c) {
  (void)t; (void)va; (void)n; (void)ctx; (void)q; (void)note; (void)v; (void)c; return TEX_HOME_OTHER;
}
void execConvertHome(Exec *e, const ExecConvert *j, uint32_t n, ExecConvertCommitFn fn, void *ctx) {
  (void)e; (void)j; (void)n; fn(ctx, 0);
}
// The way home: a read-only texture is added and removed again. Adding it waits for the surfaces below and takes their claim.
TexErr texAdd(Tex *t, const TexDesc *d, uint64_t va, uint32_t h, uint32_t st, int writable, TexId *out) {
  (void)t;
  TexLayout l; char why[96];
  if (writable || !h || st || texLayout(d, &l, why) != TEX_OK || va % 256) { printf("a visitor the old engine would not take\n"); exit(2); }
  if (refuse_reads) return TEX_E_FULL;
  const uint32_t k = newer(va, l.bytes, 1);
  if (k) say('R');
  pthread_mutex_lock(&mu); brought += k; visitors++; reads_open = 1; pthread_mutex_unlock(&mu);
  if (slow_reads) usleep(200000);
  pthread_mutex_lock(&mu); reads_open = 0; pthread_mutex_unlock(&mu);
  *out = 77;
  return TEX_OK;
}
void texRemove(Tex *t, TexId id, uint64_t after) { (void)t; (void)after; pthread_mutex_lock(&mu); visitors -= id == 77; pthread_mutex_unlock(&mu); }
void *memHostBegin(Mem *m, uint64_t va, uint64_t n, uint32_t access, uint64_t *bad) {   // a CPU read brings the bytes home too
  (void)m; (void)bad;
  if (unreadable || access != MEM_R) return NULL;
  if (newer(va, n, 1)) say('C');
  return &memory;
}
void memHostEnd(Mem *m, uint64_t va, uint64_t n) { (void)m; (void)va; (void)n; }
void texCommitGpuRawRange(Tex *t, uint64_t va, uint64_t n) { (void)t; if (!busy) (void)newer(va, n, 2); }
void texRetire(Tex *t, uint64_t va, uint64_t n) { (void)t; (void)va; (void)n; }
void texSetOutside(Tex *t, int (*c)(void *, uint32_t, uint32_t), void *x) { (void)t; (void)c; (void)x; }
void texInvalidateRawRange(Tex *t, uint64_t va, uint64_t n) { (void)t; (void)va; (void)n; say('I'); }
void texRawWrote(Tex *t, const TexRawWrite *w, int held) { (void)held; texInvalidateRawRange(t, w->va, w->bytes); }
// the executor
static int places_on;
static uint32_t first_told = 99;   // the last one that execTextureFirst changed
// By handle, as the executor has it: the first needed level, and which 4 KiB of guest memory
// were converted into each level it holds.
enum { TEXTURES = 1 << 13, CELLS = PAGES * PAGE / 4096 / 64 };
static uint8_t told[TEXTURES];
static uint64_t filled[TEXTURES][16][CELLS];
static void cover(uint64_t *c, const GpuConvertJob *j) { for (uint64_t k = (j->va - VA) / 4096; k <= (j->va + j->bytes - 1 - VA) / 4096 && k < CELLS * 64; k++) c[k / 64] |= 1ull << k % 64; }
void execTextureFirst(Exec *e, ExecHandle h, uint32_t first, int raise);
// What the executor has encoded. hold_encode: it is busy, conversions wait in line until encode_held.
static int hold_encode;
static GpuConvertJob in_line[256]; static uint32_t nin_line; static uint64_t encoded_to;
__attribute__((unused)) static void encode_held(void) { if (g_exec_convert_note && nin_line) g_exec_convert_note(in_line, nin_line); nin_line = 0; hold_encode = 0; }
static void jobs_in(const GpuConvertJob *j, uint32_t n) {   // a job for a finer level makes its texture larger
  if (g_exec_convert_note && !hold_encode) g_exec_convert_note(j, n);
  for (uint32_t i = 0; hold_encode && i < n && nin_line < 256; i++) in_line[nin_line++] = j[i];
  for (uint32_t i = 0; places_on && i < n; i++) {
    if (!j[i].texture || j[i].to_title) continue;
    execTextureFirst(NULL, j[i].texture, j[i].level, 0);
    cover(filled[j[i].texture % TEXTURES][j[i].level & 15], &j[i]);
  }
}
static void queued(char c, uint32_t n) { say(c); pthread_mutex_lock(&mu); converted += c == 'U' ? n : 0; arrivals++; pthread_mutex_unlock(&mu); }
uint64_t execArrivalEpoch(Exec *e) { (void)e; return arrivals; }
uint64_t execExecutedArrival(Exec *e) { (void)e; return hold_encode ? encoded_to : arrivals; }
int execQueueWaits(Exec *e, uint32_t q) { (void)e; (void)q; return 0; }
void execConvertAsyncMaintBackground(Exec *e, const ExecConvert *j, uint32_t n, ExecConvertCommitFn f, void *c) { (void)e; (void)j; (void)f; (void)c; queued('X', n); }
void execConvertAsyncOnQueue(Exec *e, uint32_t q, const ExecConvert *j, uint32_t n, ExecConvertCommitFn f, void *c) { (void)e; (void)q; (void)f; (void)c;
  pthread_mutex_lock(&mu);
  for (uint32_t i = 0; i < n; i++) for (uint64_t p = (j[i].va - VA) / PART; p <= (j[i].va + j[i].bytes - 1 - VA) / PART; p++) memory[p] = COPIED;
  pthread_mutex_unlock(&mu);
  queued('W', n); }
void execConvertMaintEarlyRo(Exec *e, const ExecConvert *j, uint32_t n) { (void)e; jobs_in((const GpuConvertJob *)j, n); queued('U', n); }
uint64_t execConvertMaintOwned(Exec *e, const ExecConvert *j, uint32_t n) { (void)e; jobs_in((const GpuConvertJob *)j, n); queued('U', n); return 0; }
void execConvertMaintRevive(Exec *e, const ExecConvert *j, uint32_t n) { (void)e; jobs_in((const GpuConvertJob *)j, n); queued('U', n); }
void execConvertMaintUpload(Exec *e, const ExecConvert *j, uint32_t n) { (void)e; jobs_in((const GpuConvertJob *)j, n); queued('U', n); }
void execConvertMaintUploadGpuEnded(Exec *e, const ExecConvert *j, uint32_t n) { (void)e; jobs_in((const GpuConvertJob *)j, n); queued('U', n); }
ExecHandle execTexture(Exec *e, const ExecTextureDesc *d) { static uint32_t h = 100; (void)e; (void)d; return h++; }
ExecHandle execTextureLazy(Exec *e, const ExecTextureDesc *d) { return refuse_handles ? 0 : execTexture(e, d); }
// Shared heaps: this device has none, unless a test asks for them.
int execPlacesStart(Exec *e) { (void)e; return places_on; }
void execTexturePlace(ExecHandle h) { (void)h; }
uint32_t execTextureHeld(ExecHandle h) { (void)h; return UINT32_MAX; }
ExecHandle execTextureLazyByLevel(Exec *e, const ExecTextureDesc *d) { const ExecHandle h = places_on ? execTexture(e, d) : 0; told[h % TEXTURES] = 255; memset(filled[h % TEXTURES], 0, sizeof filled[0]); return h; }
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
void execTextureFirst(Exec *e, ExecHandle h, uint32_t first, int raise) { (void)e; (void)h; 
  uint8_t *o = &told[h % TEXTURES];
  if (!raise && first >= *o) return;
  *o = (uint8_t)(first_told = first < 255 ? first : 255);
  for (uint32_t k = 0; k < 16 && k < *o; k++) memset(filled[h % TEXTURES][k], 0, sizeof filled[0][0]);
}
void execPlacesLook(Exec *e) { (void)e; }
int execStorageRelease(Exec *e, ExecHandle h) { (void)e; (void)h; return 0; }
ExecObject *execObject(ExecHandle h) { (void)h; return NULL; }
uint32_t execTextureFormat(ExecHandle h) { (void)h; return 70; }
void execTexturePhysBytes(Exec *e, const ExecHandle *h, uint32_t n, uint64_t *b) { (void)e; (void)h; memset(b, 0, n * 8ull); }
void execReleaseAfterQueued(Exec *e, ExecHandle h) { (void)e; (void)h; }
// the rest
const XnTmOps *g_xn_tm_ops;
void gfxLock(GfxDevice *d) { (void)d; }
void gfxUnlock(GfxDevice *d) { (void)d; }
static void (*scan_resolve)(void *, const XnTmFreeDesc *, uint32_t, uint32_t *, uint32_t *), (*scan_after)(void *), (*scan_odd)(void *, uint64_t, const uint32_t *);
XnTmFree *xnTmFreeStartGame(struct GfxDevice *d, XnTm *t, void (*r)(void *, const XnTmFreeDesc *, uint32_t, uint32_t *, uint32_t *), void (*a)(void *), void (*w)(void *, uint64_t, const uint32_t *), void *c) { (void)d; (void)t; (void)c; scan_resolve = r; scan_after = a; scan_odd = w; return NULL; }
void xnTmFreePresent(XnTmFree *f) { (void)f; }
void xnTmFreeQuit(XnTmFree *f) { (void)f; }
void xnTmFreeStop(XnTmFree *f) { (void)f; }
void xnTmFreeStatsGet(XnTmFree *f, XnTmFreeStats *s) { (void)f; (void)s; }
void xnTmFreeReport(XnTmFree *f, const char *w) { (void)f; (void)w; }

// cases
static int fails;
static const char *now;
#define CHECK(x, ...) do { if (!(x)) { printf("FAIL %s: ", now); printf(__VA_ARGS__); printf(" (said \"%s\")\n", said); fails++; } } while (0)
static XnTmGame *g; static const XnTmOps *o;
static uint32_t tex_id, tex_handle;
static const uint32_t SURF = 5;
static void begin(const char *name) {
  now = name;
  memset(in_surface, 0, sizeof in_surface); memset(memory, 0, sizeof memory); refuse_reads = refuse_handles = unreadable = busy = slow_reads = 0;
  if (!(g = xnTmGameCreate((Mem *)&mu, (Tex *)&mu, (Exec *)&mu, 64))) { printf("no owner\n"); exit(2); }
  o = g_xn_tm_ops;
  hush();
}
static void end(void) { CHECK(!visitors, "%d visitors were left in the old engine", visitors); xnTmGameDestroy(g); }
// 256 x 256, four bytes a texel, 64 KiB tiles: four pages.
static void make(void) {
  const TexDesc d = {.format = 28, .dimension = 2, .width = 256, .height = 256, .depth = 1, .levels = 1, .slices = 1, .samples = 1, .mode = 9};
  const ExecTextureDesc t = {70, 2, 256, 256, 1, 1, 1, 1, 1};
  uint32_t st = 0;
  if (!o->take(g, &d, VA, &t, 0, &tex_id, &tex_handle, &st)) { printf("%s: the owner did not take the texture\n", now); exit(2); }
}
// A draw into the surface, which lies on the texture's four pages: the order gfxMarkGpuWroteStamped has.
static void draw(void) { memset(in_surface, 1, 16); o->surface_wrote(g, 16, SURF, ++arrivals); }
static void submit(void) { o->hold(g, &tex_id, 1); o->sync(g); say('S'); o->let_go(g, &tex_id, 1); }
static const char *at(char c) { return strchr(said, c); }

// A command that uses a texture on bytes a surface has newer. The old engine: texRevive in execute, so the bytes come home, the CPU waits, then the
// texture is converted from them. An export that nobody waits for (X) could land on memory written later; the old engine has none here.
static void copy_reads_drawn(void) {
  begin("copy_reads_drawn");
  o->surface(g, SURF, VA, 4 * PAGE); make(); submit(); draw(); hush(); submit();
  CHECK(!at('X'), "a write-back on MAINT that nobody waits for");
  CHECK(at('R') && at('U') && at('R') < at('U') && at('U') < at('S'), "the surface's bytes did not come home before the conversion and the list");
  CHECK(brought == 16, "%u of 16 parts came home", brought);
  hush(); submit();
  CHECK(!strcmp(said, "S"), "nothing was drawn since, but there was work");
  end();
}
// Making the texture: the old engine's texAddOrJoin brings the bytes home there.
static void made_on_drawn(void) {
  begin("made_on_drawn");
  o->surface(g, SURF, VA, 4 * PAGE); draw(); hush(); make();
  CHECK(at('R') && brought == 16, "the bytes did not come home when the texture was made, %u of 16 parts", brought);
  CHECK(!newer(VA, 4 * PAGE, 0), "the surface still counts as newest: a later write by address would be lost to it");
  submit();
  CHECK(!at('X'), "a write-back on MAINT that nobody waits for");
  end();
}
// CreateShaderResourceView: the old engine's texRevive.
static void view_of_drawn(void) {
  begin("view_of_drawn");
  o->surface(g, SURF, VA, 4 * PAGE); make(); submit(); draw(); hush();
  o->home(g, tex_id, UINT32_MAX);
  CHECK(at('R') && brought == 16, "a new view does not bring the surface's bytes home");
  submit();
  CHECK(!at('X') && at('U'), "not converted from the bytes that came home");
  end();
}
// Only named (CopyDescriptors): the old engine's texture stays as it is. Nothing may be written back.
static void only_named(void) {
  begin("only_named");
  o->surface(g, SURF, VA, 4 * PAGE); make(); submit(); draw(); hush();
  const uint32_t w[8] = {XN_DESC_IMAGE_W0, 0, 0, 0, 7, 1, ~7u, 0};
  o->row(g, 7, 1, tex_id);
  o->name(g, w, 1); o->sync_words(g, w, 1); o->sync(g);
  CHECK(!at('X') && !at('R'), "naming alone wrote guest memory");
  CHECK(newer(VA, 4 * PAGE, 0) == 16, "the old engine lost its claim");
  hush(); submit();
  CHECK(at('R') && at('U'), "and the next command that uses it did not get the drawn bytes");
  end();
}
// CopyDescriptors of a texture that also has CPU bytes to take: the old engine's texRevive runs then, and brings the drawn bytes home.
static void named_with_cpu(void) {
  begin("named_with_cpu");
  o->surface(g, SURF, VA, 4 * PAGE); make(); submit(); draw();
  pthread_mutex_lock(&mu); memset(in_surface + 12, 0, 4); pthread_mutex_unlock(&mu);
  o->surface(g, SURF, VA, 3 * PAGE); o->hold(g, &tex_id, 1); o->sync(g); o->let_go(g, &tex_id, 1);   // everything home once
  pthread_mutex_lock(&mu); memset(in_surface, 1, 12); pthread_mutex_unlock(&mu);
  o->surface_wrote(g, 16, SURF, ++arrivals);
  xnTmWroteSpan(xnTmGameOwner(g), VA + 3 * PAGE, 64, XN_TM_W_CPU, 0);
  hush();
  const uint32_t w[8] = {XN_DESC_IMAGE_W0, 0, 0, 0, 7, 1, ~7u, 0};
  o->row(g, 7, 1, tex_id);
  o->name(g, w, 1); o->sync_words(g, w, 1);
  CHECK(at('R') && brought == 12, "a copied descriptor with CPU bytes to take did not bring the drawn bytes home (%u parts)", brought);
  end();
}
// When the bytes cannot be brought home by a visitor, a CPU read does it, and the surface has no claim any more.
static void refused(void) {
  begin("refused");
  o->surface(g, SURF, VA, 4 * PAGE); make(); submit(); draw(); hush();
  refuse_reads = 1; submit();
  CHECK(!at('X'), "a write-back on MAINT after a refusal");
  CHECK(at('C') && at('U') && at('C') < at('U') && at('U') < at('S'), "the drawn bytes did not come home another way before the conversion");
  CHECK(!newer(VA, 4 * PAGE, 0), "the surface keeps its claim");
  end();
}
// A second thread that needs the same bytes must not go on before they are there.
static _Atomic int early;
static void *second(void *x) {
  (void)x;
  for (int i = 0; i < 100000; i++) { pthread_mutex_lock(&mu); const int open = reads_open; pthread_mutex_unlock(&mu); if (open) break; usleep(10); }
  o->home(g, tex_id, UINT32_MAX);
  pthread_mutex_lock(&mu); atomic_store(&early, reads_open); pthread_mutex_unlock(&mu);
  return NULL;
}
static void two_threads(void) {
  begin("two_threads");
  o->surface(g, SURF, VA, 4 * PAGE); make(); submit(); draw(); hush();
  slow_reads = 1;
  pthread_t t; pthread_create(&t, NULL, second, NULL);
  submit();
  pthread_join(t, NULL);
  CHECK(at('R') && !atomic_load(&early), "the second thread went on while the bytes were on their way");
  end();
}
// A draw that is marked while the bytes of the one before are on their way.
static void *draws_meanwhile(void *x) {
  (void)x;
  for (int i = 0; i < 100000; i++) { pthread_mutex_lock(&mu); const int open = reads_open; pthread_mutex_unlock(&mu); if (open) break; usleep(10); }
  pthread_mutex_lock(&mu); memset(in_surface, 1, 16); pthread_mutex_unlock(&mu);
  o->surface_wrote(g, 16, SURF, 0);
  return NULL;
}
static void drawn_meanwhile(void) {
  begin("drawn_meanwhile");
  o->surface(g, SURF, VA, 4 * PAGE); make(); submit(); draw(); hush();
  slow_reads = 1;
  pthread_t t; pthread_create(&t, NULL, draws_meanwhile, NULL);
  submit();
  pthread_join(t, NULL);
  slow_reads = 0; hush(); submit();
  CHECK(!newer(VA, 4 * PAGE, 0), "a draw that came while the bytes of the one before came home was forgotten");
  end();
}
// execute()'s loop over one list, as gfx_queue.c has it.
static void run(const ExecStream *s) {
  o->hold(g, &tex_id, 1); o->sync(g);
  for (uint32_t from = 0, to; from < s->nops; from = to) {
    to = o->copied_next(g, &tex_id, 1, s, from, s->nops);
    o->copied_begin(g); say('S'); o->copied_into(g, 0, &tex_id, 1, s, from, to);
  }
  o->copied(g, 0, &tex_id, 1, s, arrivals);
  o->let_go(g, &tex_id, 1);
}
// A refusal, then a copy into the same bytes, then somebody reads them: the copy is the newest and must survive.
static void refused_then_copied(void) {
  static const char *const why[] = {"refused_then_copied", "refused_then_copied", "refused_not_readable"};
  for (int k = 0; k < 3; k++) {
    begin(why[k]);
    o->surface(g, SURF, VA, 4 * PAGE); make(); submit(); draw(); hush();
    if (k == 0) refuse_reads = 1; else refuse_handles = 1;
    unreadable = k == 2;
    const ExecCopy c = {.kind = EXEC_COPY_TO_TEXTURE, .to_texture = tex_handle, .from_va = VA + 32 * PAGE, .bytes = 4 * PAGE, .size = {256, 256, 1}};
    const ExecOp op = {EXEC_OP_COPY, 0};
    const ExecStream s = {.version = EXEC_VERSION, .ops = &op, .nops = 1, .copies = &c, .ncopies = 1};
    run(&s);
    (void)newer(VA, 4 * PAGE, 1);   // the later export
    uint32_t kept = 0;
    for (int p = 0; p < 16; p++) kept += memory[p] == COPIED;
    CHECK(kept == 16, "after a refusal the surface's old pixels were written over the copy, %u of 16 parts are left of it", kept);
    XnTmGameStats st;
    xnTmGameStatsGet(g, &st);
    CHECK(st.home_refused, "the refusal is not counted");
    CHECK(!st.claims_kept, "%llu claims counted as kept", (unsigned long long)st.claims_kept);
    end();
  }
  begin("claim_kept_counted");
  o->surface(g, SURF, VA, 4 * PAGE); make(); submit(); draw(); hush();
  refuse_handles = unreadable = busy = 1; submit();
  XnTmGameStats st;
  xnTmGameStatsGet(g, &st);
  CHECK(st.claims_kept == 4, "4 pages keep their claim, %llu counted", (unsigned long long)st.claims_kept);
  end();
}
static void copies(void) {
  ExecCopy c[3] = {{.kind = EXEC_COPY_TO_TEXTURE, .from_va = VA + 32 * PAGE, .bytes = 4 * PAGE, .size = {256, 256, 1}},
                   {.kind = EXEC_COPY_MEMORY, .from_va = VA + 40 * PAGE, .to_va = VA + PAGE, .bytes = 256},
                   {.kind = EXEC_COPY_MEMORY, .from_va = VA + 40 * PAGE, .to_va = VA + 50 * PAGE, .bytes = 256}};
  ExecLabel lb = {.va = VA + 60 * PAGE, .bytes = 8};
  static const struct { const char *name; ExecOp op[4]; uint32_t n; const char *want; } T[] = {
    {"copy_then_label", {{EXEC_OP_COPY, 0}, {EXEC_OP_LABEL, 0}}, 2, "SWS"},             // the CPU may write as soon as it sees the label
    {"copy_then_write", {{EXEC_OP_COPY, 0}, {EXEC_OP_COPY, 1}}, 2, "SWS"},              // the write is newer and must stay
    {"copy_then_draw", {{EXEC_OP_COPY, 0}, {EXEC_OP_BARRIER, 0}, {EXEC_OP_DISPATCH, 0}}, 3, "SWS"},
    {"copy_then_elsewhere", {{EXEC_OP_COPY, 0}, {EXEC_OP_COPY, 2}}, 2, "SW"},           // nothing to cut for
    {"write_then_copy", {{EXEC_OP_COPY, 1}, {EXEC_OP_COPY, 0}}, 2, "SW"},
    {"copy_copy_label", {{EXEC_OP_COPY, 0}, {EXEC_OP_COPY, 0}, {EXEC_OP_LABEL, 0}}, 3, "SWS"},   // one piece for both
    {"copy_label_copy", {{EXEC_OP_COPY, 0}, {EXEC_OP_LABEL, 0}, {EXEC_OP_COPY, 0}}, 3, "SWSW"},
  };
  for (uint32_t i = 0; i < sizeof T / sizeof *T; i++) {
    begin(T[i].name);
    make(); submit(); hush();
    c[0].to_texture = tex_handle;
    const ExecStream s = {.version = EXEC_VERSION, .ops = T[i].op, .nops = T[i].n, .copies = c, .ncopies = 3, .labels = &lb, .nlabels = 1};
    run(&s);
    char order[64] = {0}; uint32_t n = 0;
    for (const char *p = said; *p; p++) if ((*p == 'S' || *p == 'W') && n < 63) order[n++] = *p;
    CHECK(!strcmp(order, T[i].want), "pieces and write-backs came as %s, not %s", order, T[i].want);
    end();
  }
  // The surface came home before the list and is no longer newest; its texture must hear that the memory below it changed.
  begin("copy_over_drawn");
  o->surface(g, SURF, VA, 4 * PAGE); make(); submit(); draw(); hush();
  c[0].to_texture = tex_handle;
  const ExecOp op[1] = {{EXEC_OP_COPY, 0}};
  const ExecStream s = {.version = EXEC_VERSION, .ops = op, .nops = 1, .copies = c, .ncopies = 3};
  run(&s);
  CHECK(at('R') && at('S') && at('R') < at('S') && !newer(VA, 4 * PAGE, 0), "the surface still counts as newest behind the copy: whoever reads the memory brings its old bytes back over it");
  CHECK(at('I'), "the old engine was not told that the copy changed the memory under its surface");
  end();
}

// HOME_LEVELS. 256 x 256 with all its levels: six pages, the finest one in the last four, where a surface lives.
enum { FINE = 8, ALL = 24 };   // in parts of 16 KiB
static void make_levels(void) {
  const TexDesc d = {.format = 28, .dimension = 2, .width = 256, .height = 256, .depth = 1, .levels = 9, .slices = 1, .samples = 1, .mode = 9};
  const ExecTextureDesc t = {70, 2, 256, 256, 1, 9, 1, 1, 1};
  TexLayout l; char why[96]; uint32_t st = 0;
  if (texLayout(&d, &l, why) != TEX_OK || l.bytes != ALL * (uint64_t)PART) { printf("%s: not the layout this test is made for\n", now); exit(2); }
  if (!o->take(g, &d, VA, &t, 0, &tex_id, &tex_handle, &st)) { printf("%s: the owner did not take the texture\n", now); exit(2); }
}
static void draw_parts(uint32_t from, uint32_t n) { memset(in_surface + from, 1, n); o->surface_wrote(g, 16, SURF, ++arrivals); }
static void begin_levels(const char *name, uint32_t on) { begin(name); g_xn_home_levels = on; o->surface(g, SURF, VA + FINE * PART, (ALL - FINE) * PART); }
static void end_levels(void) { end(); g_xn_home_levels = 0; }
static void use_level(uint32_t level) { const uint32_t u = XN_TM_USE(tex_id, level); o->hold(g, &u, 1); o->sync(g); say('S'); o->let_go(g, &u, 1); }
static void levels_made(void) {
  begin_levels("levels_made", 1); draw_parts(FINE, 16); hush(); make_levels();
  CHECK(!at('R') && !at('C'), "making a texture waited for a surface");
  CHECK(newer(VA, 6 * PAGE, 0) == 16, "the surface lost its claim");
  submit();
  CHECK(at('R') && brought == 16 && at('U') && at('R') < at('U') && at('U') < at('S'), "the first command that uses all levels did not get the drawn bytes (%u parts)", brought);
  end_levels();
  begin_levels("levels_off", 0); draw_parts(FINE, 16); hush(); make_levels();
  CHECK(at('R') && brought == 16, "switched off it is not as before");
  draw_parts(FINE, 16); hush(); o->home(g, tex_id, 0x1fe);
  CHECK(at('R') && brought == 16, "switched off, a view of the coarse levels is not as before");
  end_levels();
}
static void levels_view(void) {
  begin_levels("levels_view", 1); make_levels(); submit(); draw_parts(FINE, 16); hush();
  XnTmGameStats a, b; xnTmGameStatsGet(g, &a);
  o->home(g, tex_id, 0x1fe); use_level(1); use_level(8);
  xnTmGameStatsGet(g, &b);
  CHECK(b.homes == a.homes && b.home_unseen == a.home_unseen + 48, "%llu waits began, %llu parts were left to the surface", (unsigned long long)(b.homes - a.homes), (unsigned long long)(b.home_unseen - a.home_unseen));
  CHECK(b.home_spared == a.home_spared + 3, "%llu spared waits counted", (unsigned long long)(b.home_spared - a.home_spared));
  CHECK(!at('R') && !at('C') && newer(VA, 6 * PAGE, 0) == 16, "levels without a drawn byte waited for the surface");
  hush(); o->home(g, tex_id, 0x1ff);
  CHECK(at('R') && brought == 16, "the first view of the finest level did not get the drawn bytes (%u parts)", brought);
  submit();
  CHECK(at('U') && at('U') < at('S'), "and it was not converted from them");
  draw_parts(FINE, 16); hush(); use_level(0);
  CHECK(at('R') && brought == 16 && at('U'), "a command on the finest level alone did not get the drawn bytes (%u parts)", brought);
  draw_parts(FINE, 16); hush(); o->home(g, tex_id, XN_TM_COPY_OVER);
  CHECK(at('R') && brought == 16, "a copy over the surface left parts to it (%u came home)", brought);
  end_levels();
}
// The surface has the coarsest levels, level 1 and level 0: a view of the coarsest and the finest leaves out only what is between them.
static void levels_between(void) {
  begin("levels_between"); g_xn_home_levels = 1; o->surface(g, SURF, VA, 6 * PAGE);
  make_levels(); submit(); draw_parts(0, ALL); hush();
  o->home(g, tex_id, 0x101);
  CHECK(at('R') && !newer(VA, PAGE, 0) && !newer(VA + 2 * PAGE, 4 * PAGE, 0), "a wanted level did not come home");
  CHECK(newer(VA + PAGE, PAGE, 0) == 4, "level 1 came home for nobody");
  hush(); use_level(1);
  CHECK(at('R') && brought == 4 && at('U'), "and the command that uses it did not get its bytes (%u parts)", brought);
  end_levels();
}
static void levels_named(void) {   // CopyDescriptors with CPU bytes to take: only the levels of the copied view
  for (uint32_t finest = 0; finest < 2; finest++) {
    begin_levels("levels_named", 1); make_levels(); submit(); draw_parts(FINE, 16);
    xnTmWroteSpan(xnTmGameOwner(g), VA, 64, XN_TM_W_CPU, 0);
    hush();
    const uint32_t w[8] = {XN_DESC_IMAGE_W0, 0, 0, finest << 12 | 8u << 16, 7, 1, ~7u, 0};
    o->row(g, 7, 1, tex_id);
    o->name(g, w, 1); o->sync_words(g, w, 1);
    if (finest) CHECK(!at('R') && newer(VA, 6 * PAGE, 0) == 16, "a copied view without the finest level waited for the surface");
    else CHECK(at('R') && brought == 16, "a copied view of all levels did not bring the drawn bytes home (%u parts)", brought);
    end_levels();
  }
}

static void on_alarm(int s) {   // it stood still: say so and end; nobody has to stop it from outside
  (void)s;
  static const char m[] = "FAIL test_tm_safe: stuck, ended by its own watchdog\n";
  (void)!write(1, m, sizeof m - 1);
  _exit(1);
}
int main(int argc, char **argv) {
  g_xn_home_levels = 0;   // on by default; the levels_* cases turn it on themselves
  signal(SIGALRM, on_alarm);
  alarm(60);
  static const struct { const char *name; void (*run)(void); } C[] = {{"copy_reads_drawn", copy_reads_drawn}, {"made_on_drawn", made_on_drawn}, {"view_of_drawn", view_of_drawn},
                                                                     {"only_named", only_named}, {"named_with_cpu", named_with_cpu}, {"refused", refused}, {"refused_then_copied", refused_then_copied}, {"two_threads", two_threads}, {"drawn_meanwhile", drawn_meanwhile}, {"copies", copies}, {"levels_made", levels_made}, {"levels_view", levels_view}, {"levels_between", levels_between}, {"levels_named", levels_named}};
  setvbuf(stdout, NULL, _IOLBF, 0);
  for (uint32_t i = 0; i < sizeof C / sizeof *C; i++) if (argc < 2 || !strcmp(argv[1], C[i].name)) C[i].run();
  printf("test_tm_safe: %d failed\n", fails);
  return fails != 0;
}
uint32_t execTextureShows(ExecHandle h, uint32_t level) { (void)h; (void)level; return 2; }
void execLeftBoundAdd(Exec *e, const ExecConvert *j, uint64_t va, uint64_t bytes) { (void)e; (void)j; (void)va; (void)bytes; }
int execGoneMadeByEdit(const Exec *e) { (void)e; return 0; }
